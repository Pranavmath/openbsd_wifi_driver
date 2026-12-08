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
 * TSSI (transmitter signal strength indication) closed-loop TX power
 * control setup: rtw89 rtw8852b_rfk.c, TSSI part, and its tables from
 * rtw8852b_rfk_table.c.
 *
 * rtw89 runs rtw8852b_tssi() with hwtx_en on every channel switch, which
 * includes TSSI alignment (_tssi_alimentk): the PMAC transmits test
 * packets and the TSSI code words read back correct the alignment
 * offsets. The results are kept per channel and per band and restored
 * by later channel switches and scans, as in rtw89.
 *
 * The thermal tracking tables come from the firmware's TXPWR_TRK element
 * (sc_fw.elm.txpwr_trk). rtw89 falls back to built-in tables when the
 * element is missing; rtwb requires the element, so has no such tables.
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

#include <dev/pci/rtwb_rfkpriv.h>

#define RTW8852B_TSSI_PATH_NR	2
#define _TSSI_DE_MASK		GENMASK(21, 12)

static const uint32_t _tssi_de_cck_long[RF_PATH_NUM_8852B] = {
	0x5858, 0x7858
};
static const uint32_t _tssi_de_cck_short[RF_PATH_NUM_8852B] = {
	0x5860, 0x7860
};
static const uint32_t _tssi_de_mcs_20m[RF_PATH_NUM_8852B] = {
	0x5838, 0x7838
};
static const uint32_t _tssi_de_mcs_40m[RF_PATH_NUM_8852B] = {
	0x5840, 0x7840
};
static const uint32_t _tssi_de_mcs_80m[RF_PATH_NUM_8852B] = {
	0x5848, 0x7848
};
static const uint32_t _tssi_de_mcs_80m_80m[RF_PATH_NUM_8852B] = {
	0x5850, 0x7850
};
static const uint32_t _tssi_de_mcs_5m[RF_PATH_NUM_8852B] = {
	0x5828, 0x7828
};
static const uint32_t _tssi_de_mcs_10m[RF_PATH_NUM_8852B] = {
	0x5830, 0x7830
};

/*
 * rtw8852b_rfk_table.c. The "_part_" alignment tables are left out:
 * rtw89 only calls _tssi_alignment_default with all = true.
 */
static const struct rtwb_reg5_def rtw8852b_tssi_sys_defs[] = {
	RFK_WM(0x12a8, 0x0000000f, 0x5),
	RFK_WM(0x32a8, 0x0000000f, 0x5),
	RFK_WM(0x12bc, 0x000ffff0, 0x5555),
	RFK_WM(0x32bc, 0x000ffff0, 0x5555),
	RFK_WM(0x0300, 0xff000000, 0x16),
	RFK_WM(0x0304, 0x000000ff, 0x19),
	RFK_WM(0x0314, 0xffff0000, 0x2041),
	RFK_WM(0x0318, 0xffffffff, 0x2041),
	RFK_WM(0x0318, 0xffffffff, 0x20012041),
	RFK_WM(0x0020, 0x00006000, 0x3),
	RFK_WM(0x0024, 0x00006000, 0x3),
	RFK_WM(0x0704, 0xffff0000, 0x601e),
	RFK_WM(0x2704, 0xffff0000, 0x601e),
	RFK_WM(0x0700, 0xf0000000, 0x4),
	RFK_WM(0x2700, 0xf0000000, 0x4),
	RFK_WM(0x0650, 0x3c000000, 0x0),
	RFK_WM(0x2650, 0x3c000000, 0x0),
};

static const struct rtwb_reg5_def rtw8852b_tssi_sys_a_defs_2g[] = {
	RFK_WM(0x120c, 0x000000ff, 0x33),
	RFK_WM(0x12c0, 0x0ff00000, 0x33),
	RFK_WM(0x58f8, 0x40000000, 0x1),
	RFK_WM(0x0304, 0x0000ff00, 0x1e),
};

static const struct rtwb_reg5_def rtw8852b_tssi_sys_a_defs_5g[] = {
	RFK_WM(0x120c, 0x000000ff, 0x44),
	RFK_WM(0x12c0, 0x0ff00000, 0x44),
	RFK_WM(0x58f8, 0x40000000, 0x0),
	RFK_WM(0x0304, 0x0000ff00, 0x1d),
};

static const struct rtwb_reg5_def rtw8852b_tssi_sys_b_defs_2g[] = {
	RFK_WM(0x32c0, 0x0ff00000, 0x33),
	RFK_WM(0x320c, 0x000000ff, 0x33),
	RFK_WM(0x78f8, 0x40000000, 0x1),
	RFK_WM(0x0304, 0x0000ff00, 0x1e),
};

static const struct rtwb_reg5_def rtw8852b_tssi_sys_b_defs_5g[] = {
	RFK_WM(0x32c0, 0x0ff00000, 0x44),
	RFK_WM(0x320c, 0x000000ff, 0x44),
	RFK_WM(0x78f8, 0x40000000, 0x0),
	RFK_WM(0x0304, 0x0000ff00, 0x1d),
};

static const struct rtwb_reg5_def rtw8852b_tssi_init_txpwr_defs_a[] = {
	RFK_WM(0x566c, 0x00001000, 0x0),
	RFK_WM(0x5800, 0xffffffff, 0x003f807f),
	RFK_WM(0x580c, 0x0000007f, 0x40),
	RFK_WM(0x580c, 0x0fffff00, 0x00040),
	RFK_WM(0x5810, 0xffffffff, 0x59010000),
	RFK_WM(0x5814, 0x01ffffff, 0x002d000),
	RFK_WM(0x5814, 0xf8000000, 0x00),
	RFK_WM(0x5818, 0xffffffff, 0x002c1800),
	RFK_WM(0x581c, 0x3fffffff, 0x1dc80280),
	RFK_WM(0x5820, 0xffffffff, 0x00002080),
	RFK_WM(0x580c, 0x10000000, 0x1),
	RFK_WM(0x580c, 0x40000000, 0x1),
	RFK_WM(0x5834, 0x3fffffff, 0x000115f2),
	RFK_WM(0x5838, 0x7fffffff, 0x0000121),
	RFK_WM(0x5854, 0x3fffffff, 0x000115f2),
	RFK_WM(0x5858, 0x7fffffff, 0x0000121),
	RFK_WM(0x5860, 0x80000000, 0x0),
	RFK_WM(0x5864, 0x07ffffff, 0x00801ff),
	RFK_WM(0x5898, 0xffffffff, 0x00000000),
	RFK_WM(0x589c, 0xffffffff, 0x00000000),
	RFK_WM(0x58a4, 0x000000ff, 0x16),
	RFK_WM(0x58b0, 0xffffffff, 0x00000000),
	RFK_WM(0x58b4, 0x7fffffff, 0x0a002000),
	RFK_WM(0x58b8, 0x7fffffff, 0x00007628),
	RFK_WM(0x58bc, 0x07ffffff, 0x7a7807f),
	RFK_WM(0x58c0, 0xfffe0000, 0x003f),
	RFK_WM(0x58c4, 0xffffffff, 0x0003ffff),
	RFK_WM(0x58c8, 0x00ffffff, 0x000000),
	RFK_WM(0x58c8, 0xf0000000, 0x0),
	RFK_WM(0x58cc, 0xffffffff, 0x00000000),
	RFK_WM(0x58d0, 0x07ffffff, 0x2008101),
	RFK_WM(0x58d4, 0x000000ff, 0x00),
	RFK_WM(0x58d4, 0x0003fe00, 0x0ff),
	RFK_WM(0x58d4, 0x07fc0000, 0x100),
	RFK_WM(0x58d8, 0xffffffff, 0x8008016c),
	RFK_WM(0x58dc, 0x0001ffff, 0x0807f),
	RFK_WM(0x58dc, 0xfff00000, 0x800),
	RFK_WM(0x58f0, 0x0003ffff, 0x001ff),
	RFK_WM(0x58f4, 0x000fffff, 0x000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_init_txpwr_defs_b[] = {
	RFK_WM(0x566c, 0x00001000, 0x0),
	RFK_WM(0x7800, 0xffffffff, 0x003f807f),
	RFK_WM(0x780c, 0x0000007f, 0x40),
	RFK_WM(0x780c, 0x0fffff00, 0x00040),
	RFK_WM(0x7810, 0xffffffff, 0x59010000),
	RFK_WM(0x7814, 0x01ffffff, 0x002d000),
	RFK_WM(0x7814, 0xf8000000, 0x00),
	RFK_WM(0x7818, 0xffffffff, 0x002c1800),
	RFK_WM(0x781c, 0x3fffffff, 0x1dc80280),
	RFK_WM(0x7820, 0xffffffff, 0x00002080),
	RFK_WM(0x780c, 0x10000000, 0x1),
	RFK_WM(0x780c, 0x40000000, 0x1),
	RFK_WM(0x7834, 0x3fffffff, 0x000115f2),
	RFK_WM(0x7838, 0x7fffffff, 0x0000121),
	RFK_WM(0x7854, 0x3fffffff, 0x000115f2),
	RFK_WM(0x7858, 0x7fffffff, 0x0000121),
	RFK_WM(0x7860, 0x80000000, 0x0),
	RFK_WM(0x7864, 0x07ffffff, 0x00801ff),
	RFK_WM(0x7898, 0xffffffff, 0x00000000),
	RFK_WM(0x789c, 0xffffffff, 0x00000000),
	RFK_WM(0x78a4, 0x000000ff, 0x16),
	RFK_WM(0x78b0, 0xffffffff, 0x00000000),
	RFK_WM(0x78b4, 0x7fffffff, 0x0a002000),
	RFK_WM(0x78b8, 0x7fffffff, 0x00007628),
	RFK_WM(0x78bc, 0x07ffffff, 0x7a7807f),
	RFK_WM(0x78c0, 0xfffe0000, 0x003f),
	RFK_WM(0x78c4, 0xffffffff, 0x0003ffff),
	RFK_WM(0x78c8, 0x00ffffff, 0x000000),
	RFK_WM(0x78c8, 0xf0000000, 0x0),
	RFK_WM(0x78cc, 0xffffffff, 0x00000000),
	RFK_WM(0x78d0, 0x07ffffff, 0x2008101),
	RFK_WM(0x78d4, 0x000000ff, 0x00),
	RFK_WM(0x78d4, 0x0003fe00, 0x0ff),
	RFK_WM(0x78d4, 0x07fc0000, 0x100),
	RFK_WM(0x78d8, 0xffffffff, 0x8008016c),
	RFK_WM(0x78dc, 0x0001ffff, 0x0807f),
	RFK_WM(0x78dc, 0xfff00000, 0x800),
	RFK_WM(0x78f0, 0x0003ffff, 0x001ff),
	RFK_WM(0x78f4, 0x000fffff, 0x000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_init_txpwr_he_tb_defs_a[] = {
	RFK_WM(0x58a0, 0xffffffff, 0x000000fe),
	RFK_WM(0x58e4, 0x0000007f, 0x1f),
};

static const struct rtwb_reg5_def rtw8852b_tssi_init_txpwr_he_tb_defs_b[] = {
	RFK_WM(0x78a0, 0xffffffff, 0x000000fe),
	RFK_WM(0x78e4, 0x0000007f, 0x1f),
};

static const struct rtwb_reg5_def rtw8852b_tssi_dck_defs_a[] = {
	RFK_WM(0x580c, 0x0fff0000, 0x000),
	RFK_WM(0x5814, 0x003ff000, 0x0ef),
	RFK_WM(0x5814, 0x18000000, 0x0),
};

static const struct rtwb_reg5_def rtw8852b_tssi_dck_defs_b[] = {
	RFK_WM(0x780c, 0x0fff0000, 0x000),
	RFK_WM(0x7814, 0x003ff000, 0x0ef),
	RFK_WM(0x7814, 0x18000000, 0x0),
};

static const struct rtwb_reg5_def rtw8852b_tssi_dac_gain_defs_a[] = {
	RFK_WM(0x58b0, 0x00000400, 0x1),
	RFK_WM(0x58b0, 0x00000fff, 0x000),
	RFK_WM(0x58b0, 0x00000800, 0x1),
	RFK_WM(0x5a00, 0xffffffff, 0x00000000),
	RFK_WM(0x5a04, 0xffffffff, 0x00000000),
	RFK_WM(0x5a08, 0xffffffff, 0x00000000),
	RFK_WM(0x5a0c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a10, 0xffffffff, 0x00000000),
	RFK_WM(0x5a14, 0xffffffff, 0x00000000),
	RFK_WM(0x5a18, 0xffffffff, 0x00000000),
	RFK_WM(0x5a1c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a20, 0xffffffff, 0x00000000),
	RFK_WM(0x5a24, 0xffffffff, 0x00000000),
	RFK_WM(0x5a28, 0xffffffff, 0x00000000),
	RFK_WM(0x5a2c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a30, 0xffffffff, 0x00000000),
	RFK_WM(0x5a34, 0xffffffff, 0x00000000),
	RFK_WM(0x5a38, 0xffffffff, 0x00000000),
	RFK_WM(0x5a3c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a40, 0xffffffff, 0x00000000),
	RFK_WM(0x5a44, 0xffffffff, 0x00000000),
	RFK_WM(0x5a48, 0xffffffff, 0x00000000),
	RFK_WM(0x5a4c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a50, 0xffffffff, 0x00000000),
	RFK_WM(0x5a54, 0xffffffff, 0x00000000),
	RFK_WM(0x5a58, 0xffffffff, 0x00000000),
	RFK_WM(0x5a5c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a60, 0xffffffff, 0x00000000),
	RFK_WM(0x5a64, 0xffffffff, 0x00000000),
	RFK_WM(0x5a68, 0xffffffff, 0x00000000),
	RFK_WM(0x5a6c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a70, 0xffffffff, 0x00000000),
	RFK_WM(0x5a74, 0xffffffff, 0x00000000),
	RFK_WM(0x5a78, 0xffffffff, 0x00000000),
	RFK_WM(0x5a7c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a80, 0xffffffff, 0x00000000),
	RFK_WM(0x5a84, 0xffffffff, 0x00000000),
	RFK_WM(0x5a88, 0xffffffff, 0x00000000),
	RFK_WM(0x5a8c, 0xffffffff, 0x00000000),
	RFK_WM(0x5a90, 0xffffffff, 0x00000000),
	RFK_WM(0x5a94, 0xffffffff, 0x00000000),
	RFK_WM(0x5a98, 0xffffffff, 0x00000000),
	RFK_WM(0x5a9c, 0xffffffff, 0x00000000),
	RFK_WM(0x5aa0, 0xffffffff, 0x00000000),
	RFK_WM(0x5aa4, 0xffffffff, 0x00000000),
	RFK_WM(0x5aa8, 0xffffffff, 0x00000000),
	RFK_WM(0x5aac, 0xffffffff, 0x00000000),
	RFK_WM(0x5ab0, 0xffffffff, 0x00000000),
	RFK_WM(0x5ab4, 0xffffffff, 0x00000000),
	RFK_WM(0x5ab8, 0xffffffff, 0x00000000),
	RFK_WM(0x5abc, 0xffffffff, 0x00000000),
	RFK_WM(0x5ac0, 0xffffffff, 0x00000000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_dac_gain_defs_b[] = {
	RFK_WM(0x78b0, 0x00000fff, 0x000),
	RFK_WM(0x78b0, 0x00000800, 0x1),
	RFK_WM(0x7a00, 0xffffffff, 0x00000000),
	RFK_WM(0x7a04, 0xffffffff, 0x00000000),
	RFK_WM(0x7a08, 0xffffffff, 0x00000000),
	RFK_WM(0x7a0c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a10, 0xffffffff, 0x00000000),
	RFK_WM(0x7a14, 0xffffffff, 0x00000000),
	RFK_WM(0x7a18, 0xffffffff, 0x00000000),
	RFK_WM(0x7a1c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a20, 0xffffffff, 0x00000000),
	RFK_WM(0x7a24, 0xffffffff, 0x00000000),
	RFK_WM(0x7a28, 0xffffffff, 0x00000000),
	RFK_WM(0x7a2c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a30, 0xffffffff, 0x00000000),
	RFK_WM(0x7a34, 0xffffffff, 0x00000000),
	RFK_WM(0x7a38, 0xffffffff, 0x00000000),
	RFK_WM(0x7a3c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a40, 0xffffffff, 0x00000000),
	RFK_WM(0x7a44, 0xffffffff, 0x00000000),
	RFK_WM(0x7a48, 0xffffffff, 0x00000000),
	RFK_WM(0x7a4c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a50, 0xffffffff, 0x00000000),
	RFK_WM(0x7a54, 0xffffffff, 0x00000000),
	RFK_WM(0x7a58, 0xffffffff, 0x00000000),
	RFK_WM(0x7a5c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a60, 0xffffffff, 0x00000000),
	RFK_WM(0x7a64, 0xffffffff, 0x00000000),
	RFK_WM(0x7a68, 0xffffffff, 0x00000000),
	RFK_WM(0x7a6c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a70, 0xffffffff, 0x00000000),
	RFK_WM(0x7a74, 0xffffffff, 0x00000000),
	RFK_WM(0x7a78, 0xffffffff, 0x00000000),
	RFK_WM(0x7a7c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a80, 0xffffffff, 0x00000000),
	RFK_WM(0x7a84, 0xffffffff, 0x00000000),
	RFK_WM(0x7a88, 0xffffffff, 0x00000000),
	RFK_WM(0x7a8c, 0xffffffff, 0x00000000),
	RFK_WM(0x7a90, 0xffffffff, 0x00000000),
	RFK_WM(0x7a94, 0xffffffff, 0x00000000),
	RFK_WM(0x7a98, 0xffffffff, 0x00000000),
	RFK_WM(0x7a9c, 0xffffffff, 0x00000000),
	RFK_WM(0x7aa0, 0xffffffff, 0x00000000),
	RFK_WM(0x7aa4, 0xffffffff, 0x00000000),
	RFK_WM(0x7aa8, 0xffffffff, 0x00000000),
	RFK_WM(0x7aac, 0xffffffff, 0x00000000),
	RFK_WM(0x7ab0, 0xffffffff, 0x00000000),
	RFK_WM(0x7ab4, 0xffffffff, 0x00000000),
	RFK_WM(0x7ab8, 0xffffffff, 0x00000000),
	RFK_WM(0x7abc, 0xffffffff, 0x00000000),
	RFK_WM(0x7ac0, 0xffffffff, 0x00000000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_slope_a_defs_2g[] = {
	RFK_WM(0x5608, 0x07ffffff, 0x0801008),
	RFK_WM(0x560c, 0x07ffffff, 0x0201020),
	RFK_WM(0x5610, 0x07ffffff, 0x0201008),
	RFK_WM(0x5614, 0x07ffffff, 0x0804008),
	RFK_WM(0x5618, 0x07ffffff, 0x0201008),
	RFK_WM(0x561c, 0x000001ff, 0x008),
	RFK_WM(0x561c, 0xffff0000, 0x0808),
	RFK_WM(0x5620, 0xffffffff, 0x08081e28),
	RFK_WM(0x5624, 0xffffffff, 0x08080808),
	RFK_WM(0x5628, 0xffffffff, 0x08081e28),
	RFK_WM(0x562c, 0x0000ffff, 0x0808),
	RFK_WM(0x581c, 0x00100000, 0x1),
};

static const struct rtwb_reg5_def rtw8852b_tssi_slope_a_defs_5g[] = {
	RFK_WM(0x5608, 0x07ffffff, 0x0201008),
	RFK_WM(0x560c, 0x07ffffff, 0x0201020),
	RFK_WM(0x5610, 0x07ffffff, 0x0201008),
	RFK_WM(0x5614, 0x07ffffff, 0x0201008),
	RFK_WM(0x5618, 0x07ffffff, 0x0201008),
	RFK_WM(0x561c, 0x000001ff, 0x008),
	RFK_WM(0x561c, 0xffff0000, 0x0808),
	RFK_WM(0x5620, 0xffffffff, 0x08081e08),
	RFK_WM(0x5624, 0xffffffff, 0x08080808),
	RFK_WM(0x5628, 0xffffffff, 0x08080808),
	RFK_WM(0x562c, 0x0000ffff, 0x0808),
	RFK_WM(0x581c, 0x00100000, 0x1),
};

static const struct rtwb_reg5_def rtw8852b_tssi_slope_b_defs_2g[] = {
	RFK_WM(0x7608, 0x07ffffff, 0x0801008),
	RFK_WM(0x760c, 0x07ffffff, 0x0201020),
	RFK_WM(0x7610, 0x07ffffff, 0x0201008),
	RFK_WM(0x7614, 0x07ffffff, 0x0804008),
	RFK_WM(0x7618, 0x07ffffff, 0x0201008),
	RFK_WM(0x761c, 0x000001ff, 0x008),
	RFK_WM(0x761c, 0xffff0000, 0x0808),
	RFK_WM(0x7620, 0xffffffff, 0x08081e28),
	RFK_WM(0x7624, 0xffffffff, 0x08080808),
	RFK_WM(0x7628, 0xffffffff, 0x08081e28),
	RFK_WM(0x762c, 0x0000ffff, 0x0808),
	RFK_WM(0x781c, 0x00100000, 0x1),
};

static const struct rtwb_reg5_def rtw8852b_tssi_slope_b_defs_5g[] = {
	RFK_WM(0x7608, 0x07ffffff, 0x0201008),
	RFK_WM(0x760c, 0x07ffffff, 0x0201020),
	RFK_WM(0x7610, 0x07ffffff, 0x0201008),
	RFK_WM(0x7614, 0x07ffffff, 0x0201008),
	RFK_WM(0x7618, 0x07ffffff, 0x0201008),
	RFK_WM(0x761c, 0x000001ff, 0x008),
	RFK_WM(0x761c, 0xffff0000, 0x0808),
	RFK_WM(0x7620, 0xffffffff, 0x08081e08),
	RFK_WM(0x7624, 0xffffffff, 0x08080808),
	RFK_WM(0x7628, 0xffffffff, 0x08080808),
	RFK_WM(0x762c, 0x0000ffff, 0x0808),
	RFK_WM(0x781c, 0x00100000, 0x1),
};

static const struct rtwb_reg5_def rtw8852b_tssi_align_a_2g_all_defs[] = {
	RFK_WM(0x5604, 0x80000000, 0x1),
	RFK_WM(0x5600, 0x3fffffff, 0x3f2d2721),
	RFK_WM(0x5604, 0x003fffff, 0x010101),
	RFK_WM(0x5630, 0x3fffffff, 0x01ef27af),
	RFK_WM(0x5634, 0x3fffffff, 0x00000075),
	RFK_WM(0x5638, 0x000fffff, 0x00000),
	RFK_WM(0x563c, 0x3fffffff, 0x017f13ae),
	RFK_WM(0x5640, 0x3fffffff, 0x0000006e),
	RFK_WM(0x5644, 0x000fffff, 0x00000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_align_a_5g1_all_defs[] = {
	RFK_WM(0x5604, 0x80000000, 0x1),
	RFK_WM(0x5600, 0x3fffffff, 0x3f2d2721),
	RFK_WM(0x5604, 0x003fffff, 0x010101),
	RFK_WM(0x5630, 0x3fffffff, 0x016037e7),
	RFK_WM(0x5634, 0x3fffffff, 0x0000006f),
	RFK_WM(0x5638, 0x000fffff, 0x00000),
	RFK_WM(0x563c, 0x3fffffff, 0x00000000),
	RFK_WM(0x5640, 0x3fffffff, 0x00000000),
	RFK_WM(0x5644, 0x000fffff, 0x00000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_align_a_5g2_all_defs[] = {
	RFK_WM(0x5604, 0x80000000, 0x1),
	RFK_WM(0x5600, 0x3fffffff, 0x3f2d2721),
	RFK_WM(0x5604, 0x003fffff, 0x010101),
	RFK_WM(0x5630, 0x3fffffff, 0x01f053f1),
	RFK_WM(0x5634, 0x3fffffff, 0x00000070),
	RFK_WM(0x5638, 0x000fffff, 0x00000),
	RFK_WM(0x563c, 0x3fffffff, 0x00000000),
	RFK_WM(0x5640, 0x3fffffff, 0x00000000),
	RFK_WM(0x5644, 0x000fffff, 0x00000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_align_a_5g3_all_defs[] = {
	RFK_WM(0x5604, 0x80000000, 0x1),
	RFK_WM(0x5600, 0x3fffffff, 0x3f2d2721),
	RFK_WM(0x5604, 0x003fffff, 0x010101),
	RFK_WM(0x5630, 0x3fffffff, 0x01c047ee),
	RFK_WM(0x5634, 0x3fffffff, 0x00000070),
	RFK_WM(0x5638, 0x000fffff, 0x00000),
	RFK_WM(0x563c, 0x3fffffff, 0x00000000),
	RFK_WM(0x5640, 0x3fffffff, 0x00000000),
	RFK_WM(0x5644, 0x000fffff, 0x00000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_align_b_2g_all_defs[] = {
	RFK_WM(0x7604, 0x80000000, 0x1),
	RFK_WM(0x7600, 0x3fffffff, 0x3f2d2721),
	RFK_WM(0x7604, 0x003fffff, 0x010101),
	RFK_WM(0x7630, 0x3fffffff, 0x01ff2bb5),
	RFK_WM(0x7634, 0x3fffffff, 0x00000078),
	RFK_WM(0x7638, 0x000fffff, 0x00000),
	RFK_WM(0x763c, 0x3fffffff, 0x018f2bb0),
	RFK_WM(0x7640, 0x3fffffff, 0x00000072),
	RFK_WM(0x7644, 0x000fffff, 0x00000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_align_b_5g1_all_defs[] = {
	RFK_WM(0x7604, 0x80000000, 0x1),
	RFK_WM(0x7600, 0x3fffffff, 0x3f2d2721),
	RFK_WM(0x7604, 0x003fffff, 0x010101),
	RFK_WM(0x7630, 0x3fffffff, 0x009003da),
	RFK_WM(0x7634, 0x3fffffff, 0x00000069),
	RFK_WM(0x7638, 0x000fffff, 0x00000),
	RFK_WM(0x763c, 0x3fffffff, 0x00000000),
	RFK_WM(0x7640, 0x3fffffff, 0x00000000),
	RFK_WM(0x7644, 0x000fffff, 0x00000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_align_b_5g2_all_defs[] = {
	RFK_WM(0x7604, 0x80000000, 0x1),
	RFK_WM(0x7600, 0x3fffffff, 0x3f2d2721),
	RFK_WM(0x7604, 0x003fffff, 0x010101),
	RFK_WM(0x7630, 0x3fffffff, 0x013027e6),
	RFK_WM(0x7634, 0x3fffffff, 0x00000069),
	RFK_WM(0x7638, 0x000fffff, 0x00000),
	RFK_WM(0x763c, 0x3fffffff, 0x00000000),
	RFK_WM(0x7640, 0x3fffffff, 0x00000000),
	RFK_WM(0x7644, 0x000fffff, 0x00000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_align_b_5g3_all_defs[] = {
	RFK_WM(0x7604, 0x80000000, 0x1),
	RFK_WM(0x7600, 0x3fffffff, 0x3f2d2721),
	RFK_WM(0x7604, 0x003fffff, 0x010101),
	RFK_WM(0x7630, 0x3fffffff, 0x009003da),
	RFK_WM(0x7634, 0x3fffffff, 0x00000069),
	RFK_WM(0x7638, 0x000fffff, 0x00000),
	RFK_WM(0x763c, 0x3fffffff, 0x00000000),
	RFK_WM(0x7640, 0x3fffffff, 0x00000000),
	RFK_WM(0x7644, 0x000fffff, 0x00000),
};

static const struct rtwb_reg5_def rtw8852b_tssi_slope_defs_a[] = {
	RFK_WM(0x5814, 0x00000800, 0x1),
	RFK_WM(0x581c, 0x20000000, 0x1),
	RFK_WM(0x5814, 0x20000000, 0x1),
};

static const struct rtwb_reg5_def rtw8852b_tssi_slope_defs_b[] = {
	RFK_WM(0x7814, 0x00000800, 0x1),
	RFK_WM(0x781c, 0x20000000, 0x1),
	RFK_WM(0x7814, 0x20000000, 0x1),
};

/* _tssi_rf_setting */
static void
rtwb_tssi_rf_setting(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	if (chan->band_type == RTW89_BAND_2G)
		rtwb_phy_write_rf_v1(sc, path, RR_TXPOW, RR_TXPOW_TXG, 0x1);
	else
		rtwb_phy_write_rf_v1(sc, path, RR_TXPOW, RR_TXPOW_TXA, 0x1);
}

/* _tssi_set_sys */
static void
rtwb_tssi_set_sys(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	int is_2g = chan->band_type == RTW89_BAND_2G;

	rtwb_rfk_parser(sc, rtw8852b_tssi_sys_defs);

	if (path == RF_PATH_A)
		rtwb_rfk_parser_by_cond(sc, is_2g,
		    rtw8852b_tssi_sys_a_defs_2g, rtw8852b_tssi_sys_a_defs_5g);
	else
		rtwb_rfk_parser_by_cond(sc, is_2g,
		    rtw8852b_tssi_sys_b_defs_2g, rtw8852b_tssi_sys_b_defs_5g);
}

/* _tssi_ini_txpwr_ctrl_bb */
static void
rtwb_tssi_ini_txpwr_ctrl_bb(struct rtwb_softc *sc, int path)
{
	rtwb_rfk_parser_by_cond(sc, path == RF_PATH_A,
	    rtw8852b_tssi_init_txpwr_defs_a, rtw8852b_tssi_init_txpwr_defs_b);
}

/* _tssi_ini_txpwr_ctrl_bb_he_tb */
static void
rtwb_tssi_ini_txpwr_ctrl_bb_he_tb(struct rtwb_softc *sc, int path)
{
	rtwb_rfk_parser_by_cond(sc, path == RF_PATH_A,
	    rtw8852b_tssi_init_txpwr_he_tb_defs_a,
	    rtw8852b_tssi_init_txpwr_he_tb_defs_b);
}

/* _tssi_set_dck */
static void
rtwb_tssi_set_dck(struct rtwb_softc *sc, int path)
{
	rtwb_rfk_parser_by_cond(sc, path == RF_PATH_A,
	    rtw8852b_tssi_dck_defs_a, rtw8852b_tssi_dck_defs_b);
}

/*
 * The thermal offset table of _tssi_set_tmeter_tbl: entries 0-31 are the
 * negated "down" deltas, entries 63 down to 32 the "up" deltas, each
 * series repeating its last delta once exhausted.
 */
static void
rtwb_tssi_thm_ofst(int8_t thm_ofst[64], const int8_t *thm_up,
    const int8_t *thm_down)
{
	int i, j;

	i = 0;
	for (j = 0; j < 32; j++)
		thm_ofst[j] = i < DELTA_SWINGIDX_SIZE ?
		    -thm_down[i++] : -thm_down[DELTA_SWINGIDX_SIZE - 1];

	i = 1;
	for (j = 63; j >= 32; j--)
		thm_ofst[j] = i < DELTA_SWINGIDX_SIZE ?
		    thm_up[i++] : thm_up[DELTA_SWINGIDX_SIZE - 1];
}

/* RTW8852B_TSSI_GET_VAL: four table bytes, little-endian. */
static uint32_t
rtwb_tssi_get_val(const int8_t *ptr, int idx)
{
	uint32_t val = 0;
	int i;

	for (i = 0; i < 4; i++)
		val |= (uint32_t)(uint8_t)ptr[idx + i] << (8 * i);
	return val;
}

/* _tssi_set_tmeter_tbl */
static void
rtwb_tssi_set_tmeter_tbl(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	const struct rtwb_fw_elm_info *elm = &sc->sc_fw.elm;
	struct rtwb_tssi_info *tssi_info = &sc->sc_rfk.tssi;
	const int8_t *thm_up_a, *thm_down_a, *thm_up_b, *thm_down_b;
	int8_t thm_ofst[64] = { 0 };
	uint8_t thermal;
	uint32_t tmp;
	int i;

	switch (chan->subband_type) {
	default:
	case RTW89_CH_2G:
		thm_up_a = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_2GA_P][0];
		thm_down_a = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_2GA_N][0];
		thm_up_b = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_2GB_P][0];
		thm_down_b = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_2GB_N][0];
		break;
	case RTW89_CH_5G_BAND_1:
		thm_up_a = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GA_P][0];
		thm_down_a = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GA_N][0];
		thm_up_b = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GB_P][0];
		thm_down_b = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GB_N][0];
		break;
	case RTW89_CH_5G_BAND_3:
		thm_up_a = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GA_P][1];
		thm_down_a = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GA_N][1];
		thm_up_b = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GB_P][1];
		thm_down_b = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GB_N][1];
		break;
	case RTW89_CH_5G_BAND_4:
		thm_up_a = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GA_P][2];
		thm_down_a = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GA_N][2];
		thm_up_b = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GB_P][2];
		thm_down_b = elm->txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_5GB_N][2];
		break;
	}

	if (path == RF_PATH_A) {
		thermal = tssi_info->thermal[RF_PATH_A];
		DPRINTF(("%s: [TSSI] ch=%d thermal_pathA=0x%x\n", DEVNAME(sc),
		    chan->channel, thermal));

		rtwb_phy_write32_mask(sc, R_P0_TMETER, B_P0_TMETER_DIS, 0x0);
		rtwb_phy_write32_mask(sc, R_P0_TMETER, B_P0_TMETER_TRK, 0x1);

		if (thermal == 0xff) {
			rtwb_phy_write32_mask(sc, R_P0_TMETER, B_P0_TMETER, 32);
			rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_VAL,
			    32);
			for (i = 0; i < 64; i += 4)
				rtwb_phy_write32(sc, R_P0_TSSI_BASE + i, 0x0);
		} else {
			rtwb_phy_write32_mask(sc, R_P0_TMETER, B_P0_TMETER,
			    thermal);
			rtwb_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_VAL,
			    thermal);

			rtwb_tssi_thm_ofst(thm_ofst, thm_up_a, thm_down_a);
			for (i = 0; i < 64; i += 4) {
				tmp = rtwb_tssi_get_val(thm_ofst, i);
				rtwb_phy_write32(sc, R_P0_TSSI_BASE + i, tmp);
			}
		}
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, R_P0_RFCTM_RDY, 0x1);
		rtwb_phy_write32_mask(sc, R_P0_RFCTM, R_P0_RFCTM_RDY, 0x0);
	} else {
		thermal = tssi_info->thermal[RF_PATH_B];
		DPRINTF(("%s: [TSSI] ch=%d thermal_pathB=0x%x\n", DEVNAME(sc),
		    chan->channel, thermal));

		rtwb_phy_write32_mask(sc, R_P1_TMETER, B_P1_TMETER_DIS, 0x0);
		rtwb_phy_write32_mask(sc, R_P1_TMETER, B_P1_TMETER_TRK, 0x1);

		if (thermal == 0xff) {
			rtwb_phy_write32_mask(sc, R_P1_TMETER, B_P1_TMETER, 32);
			rtwb_phy_write32_mask(sc, R_P1_RFCTM, B_P1_RFCTM_VAL,
			    32);
			for (i = 0; i < 64; i += 4)
				rtwb_phy_write32(sc, R_TSSI_THOF + i, 0x0);
		} else {
			rtwb_phy_write32_mask(sc, R_P1_TMETER, B_P1_TMETER,
			    thermal);
			rtwb_phy_write32_mask(sc, R_P1_RFCTM, B_P1_RFCTM_VAL,
			    thermal);

			rtwb_tssi_thm_ofst(thm_ofst, thm_up_b, thm_down_b);
			for (i = 0; i < 64; i += 4) {
				tmp = rtwb_tssi_get_val(thm_ofst, i);
				rtwb_phy_write32(sc, R_TSSI_THOF + i, tmp);
			}
		}
		rtwb_phy_write32_mask(sc, R_P1_RFCTM, R_P1_RFCTM_RDY, 0x1);
		rtwb_phy_write32_mask(sc, R_P1_RFCTM, R_P1_RFCTM_RDY, 0x0);
	}
}

/* _tssi_set_dac_gain_tbl */
static void
rtwb_tssi_set_dac_gain_tbl(struct rtwb_softc *sc, int path)
{
	rtwb_rfk_parser_by_cond(sc, path == RF_PATH_A,
	    rtw8852b_tssi_dac_gain_defs_a, rtw8852b_tssi_dac_gain_defs_b);
}

/* _tssi_slope_cal_org */
static void
rtwb_tssi_slope_cal_org(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	int is_2g = chan->band_type == RTW89_BAND_2G;

	if (path == RF_PATH_A)
		rtwb_rfk_parser_by_cond(sc, is_2g,
		    rtw8852b_tssi_slope_a_defs_2g,
		    rtw8852b_tssi_slope_a_defs_5g);
	else
		rtwb_rfk_parser_by_cond(sc, is_2g,
		    rtw8852b_tssi_slope_b_defs_2g,
		    rtw8852b_tssi_slope_b_defs_5g);
}

/* _tssi_alignment_default (all = true, the only way rtw89 calls it) */
static void
rtwb_tssi_alignment_default(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	uint8_t ch = chan->channel;

	if (path == RF_PATH_A) {
		if (chan->band_type == RTW89_BAND_2G)
			rtwb_rfk_parser(sc, rtw8852b_tssi_align_a_2g_all_defs);
		else if (ch >= 36 && ch <= 64)
			rtwb_rfk_parser(sc, rtw8852b_tssi_align_a_5g1_all_defs);
		else if (ch >= 100 && ch <= 144)
			rtwb_rfk_parser(sc, rtw8852b_tssi_align_a_5g2_all_defs);
		else if (ch >= 149 && ch <= 177)
			rtwb_rfk_parser(sc, rtw8852b_tssi_align_a_5g3_all_defs);
	} else {
		if (ch >= 1 && ch <= 14)
			rtwb_rfk_parser(sc, rtw8852b_tssi_align_b_2g_all_defs);
		else if (ch >= 36 && ch <= 64)
			rtwb_rfk_parser(sc, rtw8852b_tssi_align_b_5g1_all_defs);
		else if (ch >= 100 && ch <= 144)
			rtwb_rfk_parser(sc, rtw8852b_tssi_align_b_5g2_all_defs);
		else if (ch >= 149 && ch <= 177)
			rtwb_rfk_parser(sc, rtw8852b_tssi_align_b_5g3_all_defs);
	}
}

/* _tssi_set_tssi_slope */
static void
rtwb_tssi_set_tssi_slope(struct rtwb_softc *sc, int path)
{
	rtwb_rfk_parser_by_cond(sc, path == RF_PATH_A,
	    rtw8852b_tssi_slope_defs_a, rtw8852b_tssi_slope_defs_b);
}

/* _tssi_set_tssi_track */
static void
rtwb_tssi_set_tssi_track(struct rtwb_softc *sc, int path)
{
	if (path == RF_PATH_A)
		rtwb_phy_write32_mask(sc, R_P0_TSSIC, B_P0_TSSIC_BYPASS, 0x0);
	else
		rtwb_phy_write32_mask(sc, R_P1_TSSIC, B_P1_TSSIC_BYPASS, 0x0);
}

/* _tssi_set_txagc_offset_mv_avg */
static void
rtwb_tssi_set_txagc_offset_mv_avg(struct rtwb_softc *sc, int path)
{
	if (path == RF_PATH_A)
		rtwb_phy_write32_mask(sc, R_P0_TSSI_MV_AVG, B_P0_TSSI_MV_MIX,
		    0x010);
	else
		rtwb_phy_write32_mask(sc, R_P1_TSSI_MV_AVG, B_P1_RFCTM_DEL,
		    0x010);
}

/* _tssi_enable */
static void
rtwb_tssi_enable(struct rtwb_softc *sc)
{
	int i;

	for (i = 0; i < RF_PATH_NUM_8852B; i++) {
		rtwb_tssi_set_tssi_track(sc, i);
		rtwb_tssi_set_txagc_offset_mv_avg(sc, i);

		if (i == RF_PATH_A) {
			rtwb_phy_write32_mask(sc, R_P0_TSSI_MV_AVG,
			    B_P0_TSSI_MV_CLR, 0x0);
			rtwb_phy_write32_mask(sc, R_P0_TSSI_AVG,
			    B_P0_TSSI_EN, 0x0);
			rtwb_phy_write32_mask(sc, R_P0_TSSI_AVG,
			    B_P0_TSSI_EN, 0x1);
			rtwb_phy_write_rf_v1(sc, i, RR_TXGA_V1,
			    RR_TXGA_V1_TRK_EN, 0x1);
			rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK,
			    B_P0_TSSI_RFC, 0x3);

			rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK,
			    B_P0_TSSI_OFT, 0xc0);
			rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK,
			    B_P0_TSSI_OFT_EN, 0x0);
			rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK,
			    B_P0_TSSI_OFT_EN, 0x1);

			sc->sc_rfk.is_tssi_mode[RF_PATH_A] = 1;
		} else {
			rtwb_phy_write32_mask(sc, R_P1_TSSI_MV_AVG,
			    B_P1_TSSI_MV_CLR, 0x0);
			rtwb_phy_write32_mask(sc, R_P1_TSSI_AVG,
			    B_P1_TSSI_EN, 0x0);
			rtwb_phy_write32_mask(sc, R_P1_TSSI_AVG,
			    B_P1_TSSI_EN, 0x1);
			rtwb_phy_write_rf_v1(sc, i, RR_TXGA_V1,
			    RR_TXGA_V1_TRK_EN, 0x1);
			rtwb_phy_write32_mask(sc, R_P1_TSSI_TRK,
			    B_P1_TSSI_RFC, 0x3);

			rtwb_phy_write32_mask(sc, R_P1_TSSI_TRK,
			    B_P1_TSSI_OFT, 0xc0);
			rtwb_phy_write32_mask(sc, R_P1_TSSI_TRK,
			    B_P1_TSSI_OFT_EN, 0x0);
			rtwb_phy_write32_mask(sc, R_P1_TSSI_TRK,
			    B_P1_TSSI_OFT_EN, 0x1);

			sc->sc_rfk.is_tssi_mode[RF_PATH_B] = 1;
		}
	}
}

/* _tssi_disable */
static void
rtwb_tssi_disable(struct rtwb_softc *sc)
{
	rtwb_phy_write32_mask(sc, R_P0_TSSI_AVG, B_P0_TSSI_EN, 0x0);
	rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK, B_P0_TSSI_RFC, 0x1);
	rtwb_phy_write32_mask(sc, R_P0_TSSI_MV_AVG, B_P0_TSSI_MV_CLR, 0x1);
	rtwb_phy_write32_mask(sc, R_P1_TSSI_AVG, B_P1_TSSI_EN, 0x0);
	rtwb_phy_write32_mask(sc, R_P1_TSSI_TRK, B_P1_TSSI_RFC, 0x1);
	rtwb_phy_write32_mask(sc, R_P1_TSSI_MV_AVG, B_P1_TSSI_MV_CLR, 0x1);

	sc->sc_rfk.is_tssi_mode[RF_PATH_A] = 0;
	sc->sc_rfk.is_tssi_mode[RF_PATH_B] = 0;
}

/* _tssi_get_cck_group */
static uint32_t
rtwb_tssi_get_cck_group(uint8_t ch)
{
	switch (ch) {
	case 1 ... 2:
		return 0;
	case 3 ... 5:
		return 1;
	case 6 ... 8:
		return 2;
	case 9 ... 11:
		return 3;
	case 12 ... 13:
		return 4;
	case 14:
		return 5;
	}

	return 0;
}

/*
 * Channels between two OFDM groups use the average of both groups'
 * efuse values.
 */
#define TSSI_EXTRA_GROUP_BIT		(BIT(31))
#define TSSI_EXTRA_GROUP(idx)		(TSSI_EXTRA_GROUP_BIT | (idx))
#define IS_TSSI_EXTRA_GROUP(group)	((group) & TSSI_EXTRA_GROUP_BIT)
#define TSSI_EXTRA_GET_GROUP_IDX1(group) ((group) & ~TSSI_EXTRA_GROUP_BIT)
#define TSSI_EXTRA_GET_GROUP_IDX2(group) (TSSI_EXTRA_GET_GROUP_IDX1(group) + 1)

/* _tssi_get_ofdm_group */
static uint32_t
rtwb_tssi_get_ofdm_group(uint8_t ch)
{
	switch (ch) {
	case 1 ... 2:
		return 0;
	case 3 ... 5:
		return 1;
	case 6 ... 8:
		return 2;
	case 9 ... 11:
		return 3;
	case 12 ... 14:
		return 4;
	case 36 ... 40:
		return 5;
	case 41 ... 43:
		return TSSI_EXTRA_GROUP(5);
	case 44 ... 48:
		return 6;
	case 49 ... 51:
		return TSSI_EXTRA_GROUP(6);
	case 52 ... 56:
		return 7;
	case 57 ... 59:
		return TSSI_EXTRA_GROUP(7);
	case 60 ... 64:
		return 8;
	case 100 ... 104:
		return 9;
	case 105 ... 107:
		return TSSI_EXTRA_GROUP(9);
	case 108 ... 112:
		return 10;
	case 113 ... 115:
		return TSSI_EXTRA_GROUP(10);
	case 116 ... 120:
		return 11;
	case 121 ... 123:
		return TSSI_EXTRA_GROUP(11);
	case 124 ... 128:
		return 12;
	case 129 ... 131:
		return TSSI_EXTRA_GROUP(12);
	case 132 ... 136:
		return 13;
	case 137 ... 139:
		return TSSI_EXTRA_GROUP(13);
	case 140 ... 144:
		return 14;
	case 149 ... 153:
		return 15;
	case 154 ... 156:
		return TSSI_EXTRA_GROUP(15);
	case 157 ... 161:
		return 16;
	case 162 ... 164:
		return TSSI_EXTRA_GROUP(16);
	case 165 ... 169:
		return 17;
	case 170 ... 172:
		return TSSI_EXTRA_GROUP(17);
	case 173 ... 177:
		return 18;
	}

	return 0;
}

/* _tssi_get_trim_group */
static uint32_t
rtwb_tssi_get_trim_group(uint8_t ch)
{
	switch (ch) {
	case 1 ... 8:
		return 0;
	case 9 ... 14:
		return 1;
	case 36 ... 48:
		return 2;
	case 52 ... 64:
		return 3;
	case 100 ... 112:
		return 4;
	case 116 ... 128:
		return 5;
	case 132 ... 144:
		return 6;
	case 149 ... 177:
		return 7;
	}

	return 0;
}

/* _tssi_get_ofdm_de */
static int8_t
rtwb_tssi_get_ofdm_de(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	struct rtwb_tssi_info *tssi_info = &sc->sc_rfk.tssi;
	uint32_t gidx, gidx_1st, gidx_2nd;
	int8_t de_1st, de_2nd, val;

	gidx = rtwb_tssi_get_ofdm_group(chan->channel);

	if (IS_TSSI_EXTRA_GROUP(gidx)) {
		gidx_1st = TSSI_EXTRA_GET_GROUP_IDX1(gidx);
		gidx_2nd = TSSI_EXTRA_GET_GROUP_IDX2(gidx);
		de_1st = tssi_info->tssi_mcs[path][gidx_1st];
		de_2nd = tssi_info->tssi_mcs[path][gidx_2nd];
		val = (de_1st + de_2nd) / 2;
	} else
		val = tssi_info->tssi_mcs[path][gidx];

	DPRINTF(("%s: [TSSI][TRIM] path=%d mcs group_idx=0x%x de=%d\n",
	    DEVNAME(sc), path, gidx, val));
	return val;
}

/*
 * _tssi_get_ofdm_trim_de. _tssi_get_trim_group never returns an extra
 * group, so rtw89's averaging branch here is unreachable.
 */
static int8_t
rtwb_tssi_get_ofdm_trim_de(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	struct rtwb_tssi_info *tssi_info = &sc->sc_rfk.tssi;
	uint32_t tgidx;

	tgidx = rtwb_tssi_get_trim_group(chan->channel);
	DPRINTF(("%s: [TSSI][TRIM] path=%d mcs trim_group_idx=0x%x "
	    "trim_de=%d\n", DEVNAME(sc), path, tgidx,
	    tssi_info->tssi_trim[path][tgidx]));
	return tssi_info->tssi_trim[path][tgidx];
}

/* _tssi_set_efuse_to_de */
static void
rtwb_tssi_set_efuse_to_de(struct rtwb_softc *sc,
    const struct rtwb_chan *chan)
{
	struct rtwb_tssi_info *tssi_info = &sc->sc_rfk.tssi;
	uint32_t gidx, v;
	int8_t ofdm_de, trim_de;
	int32_t val;
	int i;

	for (i = RF_PATH_A; i < RF_PATH_NUM_8852B; i++) {
		gidx = rtwb_tssi_get_cck_group(chan->channel);
		trim_de = rtwb_tssi_get_ofdm_trim_de(sc, i, chan);
		val = tssi_info->tssi_cck[i][gidx] + trim_de;

		rtwb_phy_write32_mask(sc, _tssi_de_cck_long[i], _TSSI_DE_MASK,
		    val);
		rtwb_phy_write32_mask(sc, _tssi_de_cck_short[i], _TSSI_DE_MASK,
		    val);

		/* rtw89 reads it back for a debug message. */
		v = rtwb_phy_read32_mask(sc, _tssi_de_cck_long[i],
		    _TSSI_DE_MASK);
		DPRINTF(("%s: [TSSI] path=%d cck[%u]=0x%x trim=0x%x, "
		    "CCK DE 0x%x[21:12]=0x%x\n", DEVNAME(sc), i, gidx,
		    tssi_info->tssi_cck[i][gidx], trim_de,
		    _tssi_de_cck_long[i], v));

		ofdm_de = rtwb_tssi_get_ofdm_de(sc, i, chan);
		trim_de = rtwb_tssi_get_ofdm_trim_de(sc, i, chan);
		val = ofdm_de + trim_de;

		rtwb_phy_write32_mask(sc, _tssi_de_mcs_20m[i], _TSSI_DE_MASK,
		    val);
		rtwb_phy_write32_mask(sc, _tssi_de_mcs_40m[i], _TSSI_DE_MASK,
		    val);
		rtwb_phy_write32_mask(sc, _tssi_de_mcs_80m[i], _TSSI_DE_MASK,
		    val);
		rtwb_phy_write32_mask(sc, _tssi_de_mcs_80m_80m[i],
		    _TSSI_DE_MASK, val);
		rtwb_phy_write32_mask(sc, _tssi_de_mcs_5m[i], _TSSI_DE_MASK,
		    val);
		rtwb_phy_write32_mask(sc, _tssi_de_mcs_10m[i], _TSSI_DE_MASK,
		    val);

		/* rtw89 reads it back for a debug message. */
		v = rtwb_phy_read32_mask(sc, _tssi_de_mcs_20m[i],
		    _TSSI_DE_MASK);
		DPRINTF(("%s: [TSSI] path=%d mcs=0x%x trim=0x%x, "
		    "MCS DE 0x%x[21:12]=0x%x\n", DEVNAME(sc), i, ofdm_de,
		    trim_de, _tssi_de_mcs_20m[i], v));
	}
}

/* _tssi_ch_to_idx */
static uint8_t
rtwb_tssi_ch_to_idx(uint8_t channel)
{
	if (channel >= 1 && channel <= 14)
		return channel - 1;
	if (channel >= 36 && channel <= 64)
		return (channel - 36) / 2 + 14;
	if (channel >= 100 && channel <= 144)
		return ((channel - 100) / 2) + 15 + 14;
	if (channel >= 149 && channel <= 177)
		return ((channel - 149) / 2) + 38 + 14;
	return 0;
}

/* The TSSI_ALIMK_* band of a channel, as the 8852B TSSI code picks it. */
static int
rtwb_tssi_alimk_band(uint8_t channel)
{
	if (channel >= 1 && channel <= 14)
		return TSSI_ALIMK_2G;
	if (channel >= 36 && channel <= 64)
		return TSSI_ALIMK_5GL;
	if (channel >= 100 && channel <= 144)
		return TSSI_ALIMK_5GM;
	if (channel >= 149 && channel <= 177)
		return TSSI_ALIMK_5GH;
	return TSSI_ALIMK_2G;
}

/* sign_extend32 */
static int32_t
rtwb_tssi_sign_extend32(uint32_t value, int index)
{
	int shift = 31 - index;

	return (int32_t)(value << shift) >> shift;
}

/*
 * _tssi_alimentk_dump_result: rtw89 reads the alignment registers back
 * for a debug message.
 */
static void
rtwb_tssi_alimentk_dump_result(struct rtwb_softc *sc, int path)
{
	static const uint32_t regs[] = {
		R_TSSI_PA_K1, R_TSSI_PA_K2, R_P0_TSSI_ALIM1, R_P0_TSSI_ALIM3,
		R_TSSI_PA_K5, R_P0_TSSI_ALIM2, R_P0_TSSI_ALIM4, R_TSSI_PA_K8
	};
	uint32_t v;
	int i;

	for (i = 0; i < nitems(regs); i++) {
		v = rtwb_phy_read32_mask(sc, regs[i] + (path << 13), MASKDWORD);
		DPRINTF(("%s: [TSSI PA K] 0x%x = 0x%08x\n", DEVNAME(sc),
		    regs[i] + (path << 13), v));
	}
}

/* _tssi_alimentk_done: restore the alignment of the channel's band. */
static void
rtwb_tssi_alimentk_done(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	struct rtwb_tssi_info *tssi = &sc->sc_rfk.tssi;
	int band = rtwb_tssi_alimk_band(chan->channel);

	if (tssi->alignment_done[path][band]) {
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM1 + (path << 13),
		    MASKDWORD, tssi->alignment_value[path][band][0]);
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM3 + (path << 13),
		    MASKDWORD, tssi->alignment_value[path][band][1]);
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM2 + (path << 13),
		    MASKDWORD, tssi->alignment_value[path][band][2]);
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM4 + (path << 13),
		    MASKDWORD, tssi->alignment_value[path][band][3]);
	}

	rtwb_tssi_alimentk_dump_result(sc, path);
}

/* rtw8852bx_pmac_ht20_mcs7_tbl (struct rtw89_reg3_def) */
static const struct rtwb_reg5_def rtw8852bx_pmac_ht20_mcs7_tbl[] = {
	RFK_WM(0x4580, 0x0000ffff, 0x0),
	RFK_WM(0x4580, 0xffff0000, 0x0),
	RFK_WM(0x4584, 0x0000ffff, 0x0),
	RFK_WM(0x4584, 0xffff0000, 0x0),
	RFK_WM(0x4580, 0x0000ffff, 0x1),
	RFK_WM(0x4578, 0x00ffffff, 0x2018b),
	RFK_WM(0x4570, 0x03ffffff, 0x7),
	RFK_WM(0x4574, 0x03ffffff, 0x32407),
	RFK_WM(0x45b8, 0x00000010, 0x0),
	RFK_WM(0x45b8, 0x00000100, 0x0),
	RFK_WM(0x45b8, 0x00000080, 0x0),
	RFK_WM(0x45b8, 0x00000008, 0x0),
	RFK_WM(0x45a0, 0x0000ff00, 0x0),
	RFK_WM(0x45a0, 0xff000000, 0x1),
	RFK_WM(0x45a4, 0x0000ff00, 0x2),
	RFK_WM(0x45a4, 0xff000000, 0x3),
	RFK_WM(0x45b8, 0x00000020, 0x0),
	RFK_WM(0x4568, 0xe0000000, 0x0),
	RFK_WM(0x45b8, 0x00000002, 0x1),
	RFK_WM(0x456c, 0xe0000000, 0x0),
	RFK_WM(0x45b4, 0x00006000, 0x0),
	RFK_WM(0x45b4, 0x00001800, 0x1),
	RFK_WM(0x45b8, 0x00000040, 0x0),
	RFK_WM(0x45b8, 0x00000004, 0x0),
	RFK_WM(0x45b8, 0x00000200, 0x0),
	RFK_WM(0x4598, 0xf8000000, 0x0),
	RFK_WM(0x45b8, 0x00100000, 0x0),
	RFK_WM(0x45a8, 0x00000fc0, 0x0),
	RFK_WM(0x45b8, 0x00200000, 0x0),
	RFK_WM(0x45b0, 0x00000038, 0x0),
	RFK_WM(0x45b0, 0x000001c0, 0x0),
	RFK_WM(0x45a0, 0x000000ff, 0x0),
	RFK_WM(0x45b8, 0x00400000, 0x0),
	RFK_WM(0x4590, 0x000007ff, 0x0),
	RFK_WM(0x45b0, 0x00000e00, 0x0),
	RFK_WM(0x45ac, 0x0000001f, 0x0),
	RFK_WM(0x45b8, 0x00800000, 0x0),
	RFK_WM(0x45a8, 0x0003f000, 0x0),
	RFK_WM(0x45b8, 0x01000000, 0x0),
	RFK_WM(0x45b0, 0x00007000, 0x0),
	RFK_WM(0x45b0, 0x00038000, 0x0),
	RFK_WM(0x45a0, 0x00ff0000, 0x0),
	RFK_WM(0x45b8, 0x02000000, 0x0),
	RFK_WM(0x4590, 0x003ff800, 0x0),
	RFK_WM(0x45b0, 0x001c0000, 0x0),
	RFK_WM(0x45ac, 0x000003e0, 0x0),
	RFK_WM(0x45b8, 0x04000000, 0x0),
	RFK_WM(0x45a8, 0x00fc0000, 0x0),
	RFK_WM(0x45b8, 0x08000000, 0x0),
	RFK_WM(0x45b0, 0x00e00000, 0x0),
	RFK_WM(0x45b0, 0x07000000, 0x0),
	RFK_WM(0x45a4, 0x000000ff, 0x0),
	RFK_WM(0x45b8, 0x10000000, 0x0),
	RFK_WM(0x4594, 0x000007ff, 0x0),
	RFK_WM(0x45b0, 0x38000000, 0x0),
	RFK_WM(0x45ac, 0x00007c00, 0x0),
	RFK_WM(0x45b8, 0x20000000, 0x0),
	RFK_WM(0x45a8, 0x3f000000, 0x0),
	RFK_WM(0x45b8, 0x40000000, 0x0),
	RFK_WM(0x45b4, 0x00000007, 0x0),
	RFK_WM(0x45b4, 0x00000038, 0x0),
	RFK_WM(0x45a4, 0x00ff0000, 0x0),
	RFK_WM(0x45b8, 0x80000000, 0x0),
	RFK_WM(0x4594, 0x003ff800, 0x0),
	RFK_WM(0x45b4, 0x000001c0, 0x0),
	RFK_WM(0x4598, 0xf8000000, 0x0),
	RFK_WM(0x45b8, 0x00100000, 0x0),
	RFK_WM(0x45a8, 0x00000fc0, 0x7),
	RFK_WM(0x45b8, 0x00200000, 0x0),
	RFK_WM(0x45b0, 0x00000038, 0x0),
	RFK_WM(0x45b0, 0x000001c0, 0x0),
	RFK_WM(0x45a0, 0x000000ff, 0x0),
	RFK_WM(0x45b4, 0x06000000, 0x0),
	RFK_WM(0x45b0, 0x00000007, 0x0),
	RFK_WM(0x45b8, 0x00080000, 0x0),
	RFK_WM(0x45a8, 0x0000003f, 0x0),
	RFK_WM(0x457c, 0xffe00000, 0x1),
	RFK_WM(0x4530, 0xffffffff, 0x0),
	RFK_WM(0x4588, 0x00003fff, 0x0),
	RFK_WM(0x4598, 0x000001ff, 0x0),
	RFK_WM(0x4534, 0xffffffff, 0x0),
	RFK_WM(0x4538, 0xffffffff, 0x0),
	RFK_WM(0x453c, 0xffffffff, 0x0),
	RFK_WM(0x4588, 0x0fffc000, 0x0),
	RFK_WM(0x4598, 0x0003fe00, 0x0),
	RFK_WM(0x4540, 0xffffffff, 0x0),
	RFK_WM(0x4544, 0xffffffff, 0x0),
	RFK_WM(0x4548, 0xffffffff, 0x0),
	RFK_WM(0x458c, 0x00003fff, 0x0),
	RFK_WM(0x4598, 0x07fc0000, 0x0),
	RFK_WM(0x454c, 0xffffffff, 0x0),
	RFK_WM(0x4550, 0xffffffff, 0x0),
	RFK_WM(0x4554, 0xffffffff, 0x0),
	RFK_WM(0x458c, 0x0fffc000, 0x0),
	RFK_WM(0x459c, 0x000001ff, 0x0),
	RFK_WM(0x4558, 0xffffffff, 0x0),
	RFK_WM(0x455c, 0xffffffff, 0x0),
	RFK_WM(0x4530, 0xffffffff, 0x4e790001),
	RFK_WM(0x4588, 0x00003fff, 0x0),
	RFK_WM(0x4598, 0x000001ff, 0x1),
	RFK_WM(0x4534, 0xffffffff, 0x0),
	RFK_WM(0x4538, 0xffffffff, 0x4b),
	RFK_WM(0x45ac, 0x38000000, 0x7),
	RFK_WM(0x4588, 0xf0000000, 0x0),
	RFK_WM(0x459c, 0x7e000000, 0x0),
	RFK_WM(0x45b8, 0x00040000, 0x0),
	RFK_WM(0x45b8, 0x00020000, 0x0),
	RFK_WM(0x4590, 0xffc00000, 0x0),
	RFK_WM(0x45b8, 0x00004000, 0x0),
	RFK_WM(0x4578, 0xff000000, 0x0),
	RFK_WM(0x45b8, 0x00000400, 0x0),
	RFK_WM(0x45b8, 0x00000800, 0x0),
	RFK_WM(0x45b8, 0x00001000, 0x0),
	RFK_WM(0x45b8, 0x00002000, 0x0),
	RFK_WM(0x45b4, 0x00018000, 0x0),
	RFK_WM(0x45ac, 0x07800000, 0x0),
	RFK_WM(0x45b4, 0x00000600, 0x2),
	RFK_WM(0x459c, 0x0001fe00, 0x80),
	RFK_WM(0x45ac, 0x00078000, 0x3),
	RFK_WM(0x459c, 0x01fe0000, 0x1),
};

/* rtw8852bx_bb_set_plcp_tx (__rtw8852bx_bb_set_plcp_tx) */
static void
rtwb_tssi_bb_set_plcp_tx(struct rtwb_softc *sc)
{
	rtwb_rfk_parser(sc, rtw8852bx_pmac_ht20_mcs7_tbl);
}

/* rtw8852bx_bb_cfg_tx_path (__rtw8852bx_bb_cfg_tx_path) */
static void
rtwb_tssi_bb_cfg_tx_path(struct rtwb_softc *sc, int tx_path)
{
	rtwb_phy_write32_mask(sc, R_MAC_SEL, B_MAC_SEL_MOD, 7);

	if (tx_path == RF_PATH_A) {
		rtwb_phy_write32_mask(sc, R_TXPATH_SEL, B_TXPATH_SEL_MSK, 1);
		rtwb_phy_write32_mask(sc, R_TXNSS_MAP, B_TXNSS_MAP_MSK, 0);
	} else if (tx_path == RF_PATH_B) {
		rtwb_phy_write32_mask(sc, R_TXPATH_SEL, B_TXPATH_SEL_MSK, 2);
		rtwb_phy_write32_mask(sc, R_TXNSS_MAP, B_TXNSS_MAP_MSK, 0);
	} else if (tx_path == RF_PATH_AB) {
		rtwb_phy_write32_mask(sc, R_TXPATH_SEL, B_TXPATH_SEL_MSK, 3);
		rtwb_phy_write32_mask(sc, R_TXNSS_MAP, B_TXNSS_MAP_MSK, 4);
	}
}

/* rtw8852bx_bb_set_power (__rtw8852bx_bb_set_power), in 0.25 dBm */
static void
rtwb_tssi_bb_set_power(struct rtwb_softc *sc, int16_t pwr_dbm)
{
	rtwb_phy_write32_mask(sc, R_MAC_SEL, B_MAC_SEL_PWR_EN, 1);
	rtwb_phy_write32_mask(sc, R_TXPWR, B_TXPWR_MSK, (uint16_t)pwr_dbm);
}

/*
 * rtw8852bx_bb_set_pmac_pkt_tx (__rtw8852bx_bb_set_pmac_pkt_tx) and
 * rtw8852bx_bb_set_pmac_tx for PKTS_TX mode, not CCK: send tx_cnt PMAC
 * test packets, one every period us, or stop.
 */
static void
rtwb_tssi_bb_set_pmac_pkt_tx(struct rtwb_softc *sc, int enable,
    uint16_t tx_cnt, uint16_t period, const struct rtwb_chan *chan)
{
	if (!enable) {
		/* rtw8852bx_stop_pmac_tx */
		rtwb_phy_write32_mask(sc, R_PMAC_TX_PRD, B_PMAC_PTX_EN, 0);
		rtwb_phy_write32_mask(sc, R_PD_CTRL, B_PD_HIT_DIS, 0);
		if (chan->band_type == RTW89_BAND_2G)
			rtwb_phy_write32_clr(sc, R_RXCCA, B_RXCCA_DIS);
		return;
	}

	rtwb_phy_write32_mask(sc, R_PMAC_GNT, B_PMAC_GNT_TXEN, 1);
	rtwb_phy_write32_mask(sc, R_PMAC_GNT, B_PMAC_GNT_RXEN, 1);
	rtwb_phy_write32_mask(sc, R_PMAC_RX_CFG1, B_PMAC_OPT1_MSK, 0x3f);
	rtwb_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 0);
	rtwb_phy_write32_mask(sc, R_PD_CTRL, B_PD_HIT_DIS, 1);
	rtwb_phy_write32_set(sc, R_RXCCA, B_RXCCA_DIS);
	rtwb_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 1);

	/* rtw8852bx_start_pmac_tx */
	rtwb_phy_write32_mask(sc, R_PMAC_TX_PRD, B_PMAC_PTX_EN, 1);
	rtwb_phy_write32_mask(sc, R_PMAC_TX_PRD, B_PMAC_TX_PRD_MSK, period);
	rtwb_phy_write32_mask(sc, R_PMAC_TX_CNT, B_PMAC_TX_CNT_MSK, tx_cnt);
	rtwb_phy_write32_mask(sc, R_PMAC_TX_CTRL, B_PMAC_TXEN_DIS, 1);
	rtwb_phy_write32_mask(sc, R_PMAC_TX_CTRL, B_PMAC_TXEN_DIS, 0);
}

/* rtw8852bx_bb_tx_mode_switch (__rtw8852bx_bb_tx_mode_switch), mode 0 */
static void
rtwb_tssi_bb_tx_mode_switch(struct rtwb_softc *sc)
{
	rtwb_phy_write32_mask(sc, R_PMAC_GNT, B_PMAC_GNT_TXEN, 0);
	rtwb_phy_write32_mask(sc, R_PMAC_GNT, B_PMAC_GNT_RXEN, 0);
	rtwb_phy_write32_mask(sc, R_PMAC_RX_CFG1, B_PMAC_OPT1_MSK, 0);
	rtwb_phy_write32_mask(sc, R_PMAC_RXMOD, B_PMAC_RXMOD_MSK, 0);
	rtwb_phy_write32_mask(sc, R_MAC_SEL, B_MAC_SEL_DPD_EN, 0);
	rtwb_phy_write32_mask(sc, R_MAC_SEL, B_MAC_SEL_MOD, 0);
	rtwb_phy_write32_mask(sc, R_MAC_SEL, B_MAC_SEL_PWR_EN, 0);
}

/* struct rtw8852bx_bb_tssi_bak */
struct rtwb_tssi_bb_bak {
	uint8_t		tx_path;
	uint8_t		rx_path;
	uint32_t	p0_rfmode;
	uint32_t	p0_rfmode_ftm;
	uint32_t	p1_rfmode;
	uint32_t	p1_rfmode_ftm;
	int16_t		tx_pwr;
};

/* rtw8852bx_bb_backup_tssi (__rtw8852bx_bb_backup_tssi) */
static void
rtwb_tssi_bb_backup(struct rtwb_softc *sc, struct rtwb_tssi_bb_bak *bak)
{
	uint32_t tmp;

	bak->tx_path = rtwb_phy_read32_mask(sc, R_TXPATH_SEL,
	    B_TXPATH_SEL_MSK);
	bak->rx_path = rtwb_phy_read32_mask(sc, R_CHBW_MOD_V1, B_ANT_RX_SEG0);
	bak->p0_rfmode = rtwb_phy_read32_mask(sc, R_P0_RFMODE, MASKDWORD);
	bak->p0_rfmode_ftm = rtwb_phy_read32_mask(sc, R_P0_RFMODE_FTM_RX,
	    MASKDWORD);
	bak->p1_rfmode = rtwb_phy_read32_mask(sc, R_P1_RFMODE, MASKDWORD);
	bak->p1_rfmode_ftm = rtwb_phy_read32_mask(sc, R_P1_RFMODE_FTM_RX,
	    MASKDWORD);
	tmp = rtwb_phy_read32_mask(sc, R_TXPWR, B_TXPWR_MSK);
	bak->tx_pwr = rtwb_tssi_sign_extend32(tmp, 8);
}

/* rtw8852bx_bb_restore_tssi (__rtw8852bx_bb_restore_tssi) */
static void
rtwb_tssi_bb_restore(struct rtwb_softc *sc,
    const struct rtwb_tssi_bb_bak *bak)
{
	rtwb_phy_write32_mask(sc, R_TXPATH_SEL, B_TXPATH_SEL_MSK,
	    bak->tx_path);
	if (bak->tx_path == RF_AB)
		rtwb_phy_write32_mask(sc, R_TXNSS_MAP, B_TXNSS_MAP_MSK, 0x4);
	else
		rtwb_phy_write32_mask(sc, R_TXNSS_MAP, B_TXNSS_MAP_MSK, 0x0);
	rtwb_phy_write32_mask(sc, R_CHBW_MOD_V1, B_ANT_RX_SEG0, bak->rx_path);
	rtwb_phy_write32_mask(sc, R_MAC_SEL, B_MAC_SEL_PWR_EN, 1);
	rtwb_phy_write32_mask(sc, R_P0_RFMODE, MASKDWORD, bak->p0_rfmode);
	rtwb_phy_write32_mask(sc, R_P0_RFMODE_FTM_RX, MASKDWORD,
	    bak->p0_rfmode_ftm);
	rtwb_phy_write32_mask(sc, R_P1_RFMODE, MASKDWORD, bak->p1_rfmode);
	rtwb_phy_write32_mask(sc, R_P1_RFMODE_FTM_RX, MASKDWORD,
	    bak->p1_rfmode_ftm);
	rtwb_phy_write32_mask(sc, R_TXPWR, B_TXPWR_MSK,
	    (uint16_t)bak->tx_pwr);
}

/* _tssi_hw_tx (cnt 100, period 5000, as _tssi_get_cw_report calls it) */
static void
rtwb_tssi_hw_tx(struct rtwb_softc *sc, int path, int16_t pwr_dbm,
    int enable, const struct rtwb_chan *chan)
{
	uint8_t rx_path;

	if (path == RF_PATH_A)
		rx_path = RF_A;
	else if (path == RF_PATH_B)
		rx_path = RF_B;
	else if (path == RF_PATH_AB)
		rx_path = RF_AB;
	else
		rx_path = RF_ABCD; /* don't change path, but still set others */

	if (enable) {
		rtwb_tssi_bb_set_plcp_tx(sc);
		rtwb_tssi_bb_cfg_tx_path(sc, path);
		rtwb_dm_bb_ctrl_rx_path(sc, rx_path);
		rtwb_tssi_bb_set_power(sc, pwr_dbm);
	}

	rtwb_tssi_bb_set_pmac_pkt_tx(sc, enable, 100, 5000, chan);
}

/*
 * _tssi_get_cw_report: transmit at each of the first two power levels
 * and read the TSSI code word the hardware measured.
 */
static int
rtwb_tssi_get_cw_report(struct rtwb_softc *sc, int path,
    const int16_t *power, uint32_t *tssi_cw_rpt, const struct rtwb_chan *chan)
{
	static const uint32_t _tssi_trigger[RTW8852B_TSSI_PATH_NR] = {
		0x5820, 0x7820
	};
	static const uint32_t _tssi_cw_rpt_addr[RTW8852B_TSSI_PATH_NR] = {
		0x1c18, 0x3c18
	};
	const int retry = 100;
	uint32_t tx_counter, tx_counter_tmp, tmp;
	int j, k;

	for (j = 0; j < RTW8852B_TSSI_PATH_NR; j++) {
		rtwb_phy_write32_mask(sc, _tssi_trigger[path], B_P0_TSSI_EN,
		    0x0);
		rtwb_phy_write32_mask(sc, _tssi_trigger[path], B_P0_TSSI_EN,
		    0x1);

		tx_counter = rtwb_phy_read32_mask(sc, R_TX_COUNTER, MASKLWORD);

		/* rtw89 reads the trigger register for a debug message. */
		tmp = rtwb_phy_read32_mask(sc, _tssi_trigger[path], MASKDWORD);
		DPRINTF(("%s: [TSSI PA K] 0x%x = 0x%08x path=%d\n",
		    DEVNAME(sc), _tssi_trigger[path], tmp, path));

		if (j == 0)
			rtwb_tssi_hw_tx(sc, path, power[j], 1, chan);
		else
			rtwb_tssi_hw_tx(sc, RF_PATH_ABCD, power[j], 1, chan);

		tx_counter_tmp = rtwb_phy_read32_mask(sc, R_TX_COUNTER,
		    MASKLWORD) - tx_counter;
		DPRINTF(("%s: [TSSI PA K] First HWTXcounter=%d path=%d\n",
		    DEVNAME(sc), tx_counter_tmp, path));

		for (k = 0; k < retry; k++) {
			tmp = rtwb_phy_read32_mask(sc, _tssi_cw_rpt_addr[path],
			    B_TSSI_CWRPT_RDY);
			if (tmp)
				break;

			delay(30);

			tx_counter_tmp = rtwb_phy_read32_mask(sc,
			    R_TX_COUNTER, MASKLWORD) - tx_counter;
			DPRINTF(("%s: [TSSI PA K] Flow k = %d HWTXcounter=%d "
			    "path=%d\n", DEVNAME(sc), k, tx_counter_tmp, path));
		}

		if (k >= retry) {
			printf("%s: TSSI alignment: no code word report on "
			    "path %d\n", DEVNAME(sc), path);
			rtwb_tssi_hw_tx(sc, path, power[j], 0, chan);
			return 0;
		}

		tssi_cw_rpt[j] = rtwb_phy_read32_mask(sc,
		    _tssi_cw_rpt_addr[path], B_TSSI_CWRPT);

		rtwb_tssi_hw_tx(sc, path, power[j], 0, chan);

		tx_counter_tmp = rtwb_phy_read32_mask(sc, R_TX_COUNTER,
		    MASKLWORD) - tx_counter;
		DPRINTF(("%s: [TSSI PA K] Final HWTXcounter=%d path=%d\n",
		    DEVNAME(sc), tx_counter_tmp, path));
	}

	return 1;
}

/*
 * _tssi_alimentk: TSSI alignment. The PMAC transmits test packets at
 * 12 and 5 dBm (power[] is in 0.25 dB) and the measured TSSI code words
 * correct the alignment offsets. The result is kept per channel and per
 * band; a channel aligned before is restored without transmitting.
 */
static void
rtwb_tssi_alimentk(struct rtwb_softc *sc, int path,
    const struct rtwb_chan *chan)
{
	static const uint32_t bb_reg[8] = {
		0x5820, 0x7820, 0x4978, 0x58e4, 0x78e4, 0x49c0, 0x0d18, 0x0d80
	};
	static const int16_t power_2g[4] = { 48, 20, 4, 4 };
	static const int16_t power_5g[4] = { 48, 20, 4, 4 };
	static const uint32_t
	    _tssi_cw_default_addr[RTW8852B_TSSI_PATH_NR][4] = {
		{ 0x5634, 0x5630, 0x5630, 0x5630 },
		{ 0x7634, 0x7630, 0x7630, 0x7630 }
	};
	static const uint32_t _tssi_cw_default_mask[4] = {
		0x000003ff, 0x3ff00000, 0x000ffc00, 0x000003ff
	};
	struct rtwb_tssi_info *tssi = &sc->sc_rfk.tssi;
	uint32_t tssi_cw_rpt[RTW8852B_TSSI_PATH_NR] = { 0 };
	uint32_t bb_reg_backup[8] = { 0 };
	uint8_t channel = chan->channel;
	uint8_t ch_idx = rtwb_tssi_ch_to_idx(channel);
	int32_t tssi_alim_offset_1, tssi_alim_offset_2, tssi_alim_offset_3;
	int32_t aliment_diff, tssi_cw_default;
	struct rtwb_tssi_bb_bak tssi_bak;
	const int16_t *power;
	uint32_t ofst[4], tmp;
	int band, i;

	if (tssi->check_backup_aligmk[path][ch_idx]) {
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM1 + (path << 13),
		    MASKDWORD, tssi->alignment_backup_by_ch[path][ch_idx][0]);
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM3 + (path << 13),
		    MASKDWORD, tssi->alignment_backup_by_ch[path][ch_idx][1]);
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM2 + (path << 13),
		    MASKDWORD, tssi->alignment_backup_by_ch[path][ch_idx][2]);
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM4 + (path << 13),
		    MASKDWORD, tssi->alignment_backup_by_ch[path][ch_idx][3]);
		rtwb_tssi_alimentk_dump_result(sc, path);
		return;
	}

	if (chan->band_type == RTW89_BAND_2G)
		power = power_2g;
	else
		power = power_5g;
	band = rtwb_tssi_alimk_band(channel);

	rtwb_tssi_bb_backup(sc, &tssi_bak);
	for (i = 0; i < nitems(bb_reg); i++)	/* _tssi_backup_bb_registers */
		bb_reg_backup[i] = rtwb_phy_read32_mask(sc, bb_reg[i],
		    MASKDWORD);

	rtwb_phy_write32_mask(sc, R_P0_TSSI_AVG, B_P0_TSSI_AVG, 0x8);
	rtwb_phy_write32_mask(sc, R_P1_TSSI_AVG, B_P1_TSSI_AVG, 0x8);
	rtwb_phy_write32_mask(sc, R_P0_TSSI_MV_AVG, B_P0_TSSI_MV_AVG, 0x2);
	rtwb_phy_write32_mask(sc, R_P1_TSSI_MV_AVG, B_P1_TSSI_MV_AVG, 0x2);

	if (!rtwb_tssi_get_cw_report(sc, path, power, tssi_cw_rpt, chan))
		goto out;

	DPRINTF(("%s: [TSSI PA K] path %d tssi_cw_rpt %u %u\n", DEVNAME(sc),
	    path, tssi_cw_rpt[0], tssi_cw_rpt[1]));

	tmp = rtwb_phy_read32_mask(sc, _tssi_cw_default_addr[path][1],
	    _tssi_cw_default_mask[1]);
	tssi_cw_default = rtwb_tssi_sign_extend32(tmp, 8);
	tssi_alim_offset_1 = tssi_cw_rpt[0] - ((power[0] - power[1]) * 2) -
	    tssi_cw_rpt[1] + tssi_cw_default;
	aliment_diff = tssi_alim_offset_1 - tssi_cw_default;

	tmp = rtwb_phy_read32_mask(sc, _tssi_cw_default_addr[path][2],
	    _tssi_cw_default_mask[2]);
	tssi_cw_default = rtwb_tssi_sign_extend32(tmp, 8);
	tssi_alim_offset_2 = tssi_cw_default + aliment_diff;

	tmp = rtwb_phy_read32_mask(sc, _tssi_cw_default_addr[path][3],
	    _tssi_cw_default_mask[3]);
	tssi_cw_default = rtwb_tssi_sign_extend32(tmp, 8);
	tssi_alim_offset_3 = tssi_cw_default + aliment_diff;

	tmp = FIELD_PREP(B_P1_TSSI_ALIM11, (uint32_t)tssi_alim_offset_1) |
	    FIELD_PREP(B_P1_TSSI_ALIM12, (uint32_t)tssi_alim_offset_2) |
	    FIELD_PREP(B_P1_TSSI_ALIM13, (uint32_t)tssi_alim_offset_3);

	if (path == RF_PATH_A) {
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM1,
		    B_P0_TSSI_ALIM1, tmp);
		rtwb_phy_write32_mask(sc, R_P0_TSSI_ALIM2,
		    B_P0_TSSI_ALIM2, tmp);
	} else {
		rtwb_phy_write32_mask(sc, R_P1_TSSI_ALIM1,
		    B_P1_TSSI_ALIM1, tmp);
		rtwb_phy_write32_mask(sc, R_P1_TSSI_ALIM2,
		    B_P1_TSSI_ALIM2, tmp);
	}

	/* rtw89 reads the offsets back for a debug message. */
	ofst[0] = rtwb_phy_read32_mask(sc, R_P0_TSSI_ALIM3 + (path << 13),
	    B_P0_TSSI_ALIM31);
	ofst[1] = rtwb_phy_read32_mask(sc, R_P0_TSSI_ALIM1 + (path << 13),
	    B_P0_TSSI_ALIM11);
	ofst[2] = rtwb_phy_read32_mask(sc, R_P0_TSSI_ALIM1 + (path << 13),
	    B_P0_TSSI_ALIM12);
	ofst[3] = rtwb_phy_read32_mask(sc, R_P0_TSSI_ALIM1 + (path << 13),
	    B_P0_TSSI_ALIM13);
	DPRINTF(("%s: [TSSI PA K] tssi_alim_offset = 0x%x 0x%x 0x%x 0x%x\n",
	    DEVNAME(sc), ofst[0], ofst[1], ofst[2], ofst[3]));

	tssi->alignment_done[path][band] = 1;
	tssi->alignment_value[path][band][0] = rtwb_phy_read32_mask(sc,
	    R_P0_TSSI_ALIM1 + (path << 13), MASKDWORD);
	tssi->alignment_value[path][band][1] = rtwb_phy_read32_mask(sc,
	    R_P0_TSSI_ALIM3 + (path << 13), MASKDWORD);
	tssi->alignment_value[path][band][2] = rtwb_phy_read32_mask(sc,
	    R_P0_TSSI_ALIM2 + (path << 13), MASKDWORD);
	tssi->alignment_value[path][band][3] = rtwb_phy_read32_mask(sc,
	    R_P0_TSSI_ALIM4 + (path << 13), MASKDWORD);

	tssi->check_backup_aligmk[path][ch_idx] = 1;
	tssi->alignment_backup_by_ch[path][ch_idx][0] = rtwb_phy_read32_mask(sc,
	    R_P0_TSSI_ALIM1 + (path << 13), MASKDWORD);
	tssi->alignment_backup_by_ch[path][ch_idx][1] = rtwb_phy_read32_mask(sc,
	    R_P0_TSSI_ALIM3 + (path << 13), MASKDWORD);
	tssi->alignment_backup_by_ch[path][ch_idx][2] = rtwb_phy_read32_mask(sc,
	    R_P0_TSSI_ALIM2 + (path << 13), MASKDWORD);
	tssi->alignment_backup_by_ch[path][ch_idx][3] = rtwb_phy_read32_mask(sc,
	    R_P0_TSSI_ALIM4 + (path << 13), MASKDWORD);

	DPRINTF(("%s: [TSSI PA K] path %d band %d alignment 0x%08x 0x%08x "
	    "0x%08x 0x%08x\n", DEVNAME(sc), path, band,
	    tssi->alignment_value[path][band][0],
	    tssi->alignment_value[path][band][1],
	    tssi->alignment_value[path][band][2],
	    tssi->alignment_value[path][band][3]));

out:
	for (i = 0; i < nitems(bb_reg); i++)	/* _tssi_reload_bb_registers */
		rtwb_phy_write32_mask(sc, bb_reg[i], MASKDWORD,
		    bb_reg_backup[i]);
	rtwb_tssi_bb_restore(sc, &tssi_bak);
	rtwb_tssi_bb_tx_mode_switch(sc);
}

/* rtw8852b_tssi (RTW89_PHY_0, RTW89_CHANCTX_0) */
static void
rtwb_rfk_tssi_hwtx(struct rtwb_softc *sc, int hwtx_en)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	uint8_t phy_map = rtwb_coex_phymap(sc, RTW89_PHY_0, RF_AB);
	uint32_t tx_en;
	int i;

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_IQK,
	    BTC_WRFK_ONESHOT_START);

	rtwb_tssi_disable(sc);

	for (i = RF_PATH_A; i < RF_PATH_NUM_8852B; i++) {
		rtwb_tssi_rf_setting(sc, i, chan);
		rtwb_tssi_set_sys(sc, i, chan);
		rtwb_tssi_ini_txpwr_ctrl_bb(sc, i);
		rtwb_tssi_ini_txpwr_ctrl_bb_he_tb(sc, i);
		rtwb_tssi_set_dck(sc, i);
		rtwb_tssi_set_tmeter_tbl(sc, i, chan);
		rtwb_tssi_set_dac_gain_tbl(sc, i);
		rtwb_tssi_slope_cal_org(sc, i, chan);
		rtwb_tssi_alignment_default(sc, i, chan);
		rtwb_tssi_set_tssi_slope(sc, i);

		rtwb_mac_stop_sch_tx(sc, &tx_en);
		rtwb_rfk_tmac_tx_pause(sc, 1);
		if (hwtx_en)
			rtwb_tssi_alimentk(sc, i, chan);
		rtwb_rfk_tmac_tx_pause(sc, 0);
		rtwb_mac_resume_sch_tx(sc, tx_en);
	}

	rtwb_tssi_enable(sc);
	rtwb_tssi_set_efuse_to_de(sc, chan);

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_IQK,
	    BTC_WRFK_ONESHOT_STOP);
}

/* rtw8852b_tssi as rtw8852b_rfk_channel calls it: hwtx_en = true */
void
rtwb_rfk_tssi(struct rtwb_softc *sc)
{
	rtwb_rfk_tssi_hwtx(sc, 1);
}

/* rtw8852b_tssi_scan (RTW89_PHY_0, current channel) */
void
rtwb_rfk_tssi_scan(struct rtwb_softc *sc)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	int band = rtwb_tssi_alimk_band(chan->channel);
	int i;

	rtwb_tssi_disable(sc);

	for (i = RF_PATH_A; i < RTW8852B_TSSI_PATH_NR; i++) {
		rtwb_tssi_rf_setting(sc, i, chan);
		rtwb_tssi_set_sys(sc, i, chan);
		rtwb_tssi_set_tmeter_tbl(sc, i, chan);

		if (sc->sc_rfk.tssi.alignment_done[i][band])
			rtwb_tssi_alimentk_done(sc, i, chan);
		else
			rtwb_tssi_alignment_default(sc, i, chan);
	}

	rtwb_tssi_enable(sc);
	rtwb_tssi_set_efuse_to_de(sc, chan);
}

/*
 * rtw8852b_rfk_scan: rtw8852b_wifi_scan_notify and
 * rtw8852b_tssi_default_txagc (RTW89_PHY_0, RTW89_CHANCTX_0).
 */
void
rtwb_rfk_scan(struct rtwb_softc *sc, int start)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	uint32_t v0, v1;

	if (start) {
		if (!sc->sc_rfk.is_tssi_mode[RF_PATH_A] &&
		    !sc->sc_rfk.is_tssi_mode[RF_PATH_B])
			rtwb_rfk_tssi_hwtx(sc, 1);
		return;
	}

	/* rtw89 reads the offsets for a debug message, before and after. */
	v0 = rtwb_phy_read32_mask(sc, R_P0_TSSI_TRK, B_P0_TSSI_OFT);
	v1 = rtwb_phy_read32_mask(sc, R_P1_TSSI_TRK, B_P1_TSSI_OFT);
	DPRINTF(("%s: SCAN_END 0x5818[7:0]=0x%x 0x7818[7:0]=0x%x\n",
	    DEVNAME(sc), v0, v1));

	rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK, B_P0_TSSI_OFT, 0xc0);
	rtwb_phy_write32_mask(sc, R_P1_TSSI_TRK, B_P1_TSSI_OFT, 0xc0);
	rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK, B_P0_TSSI_OFT_EN, 0x0);
	rtwb_phy_write32_mask(sc, R_P0_TSSI_TRK, B_P0_TSSI_OFT_EN, 0x1);
	rtwb_phy_write32_mask(sc, R_P1_TSSI_TRK, B_P1_TSSI_OFT_EN, 0x0);
	rtwb_phy_write32_mask(sc, R_P1_TSSI_TRK, B_P1_TSSI_OFT_EN, 0x1);

	rtwb_tssi_alimentk_done(sc, RF_PATH_A, chan);
	rtwb_tssi_alimentk_done(sc, RF_PATH_B, chan);

	v0 = rtwb_phy_read32_mask(sc, R_P0_TSSI_TRK, B_P0_TSSI_OFT);
	v1 = rtwb_phy_read32_mask(sc, R_P1_TSSI_TRK, B_P1_TSSI_OFT);
	DPRINTF(("%s: SCAN_END 0x5818[7:0]=0x%x 0x7818[7:0]=0x%x\n",
	    DEVNAME(sc), v0, v1));
}
