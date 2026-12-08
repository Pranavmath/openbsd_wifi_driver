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
 * includes TSSI alignment (_tssi_alimentk): it makes the PMAC transmit
 * test packets and reads back the TSSI code words. Those packets go out on
 * the air, so rtwb never runs the alignment. The alignment registers
 * keep the defaults written by _tssi_alignment_default, as they would be
 * on a band rtw89 has not aligned yet, and rtw8852b_tssi_scan's
 * "alignment done" branch (_tssi_alimentk_done) is unreachable.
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

/*
 * rtw8852b_tssi (RTW89_PHY_0, RTW89_CHANCTX_0) without TSSI alignment:
 * rtw89 passes hwtx_en = true and runs _tssi_alimentk for each path
 * between the TX pause and resume, which transmits on the air (see the
 * comment at the top of this file).
 */
void
rtwb_rfk_tssi(struct rtwb_softc *sc)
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
		/* _tssi_alimentk is not run: it transmits. */
		rtwb_rfk_tmac_tx_pause(sc, 0);
		rtwb_mac_resume_sch_tx(sc, tx_en);
	}

	rtwb_tssi_enable(sc);
	rtwb_tssi_set_efuse_to_de(sc, chan);

	rtwb_coex_ntfy_wl_rfk(sc, phy_map, BTC_WRFKT_IQK,
	    BTC_WRFK_ONESHOT_STOP);
}

/*
 * rtw8852b_tssi_scan (RTW89_PHY_0, current channel). alignment_done is
 * only set by _tssi_alimentk, which rtwb never runs, so every band takes
 * the _tssi_alignment_default branch.
 */
void
rtwb_rfk_tssi_scan(struct rtwb_softc *sc)
{
	const struct rtwb_chan *chan = &sc->sc_chan;
	int i;

	rtwb_tssi_disable(sc);

	for (i = RF_PATH_A; i < RTW8852B_TSSI_PATH_NR; i++) {
		rtwb_tssi_rf_setting(sc, i, chan);
		rtwb_tssi_set_sys(sc, i, chan);
		rtwb_tssi_set_tmeter_tbl(sc, i, chan);
		rtwb_tssi_alignment_default(sc, i, chan);
	}

	rtwb_tssi_enable(sc);
	rtwb_tssi_set_efuse_to_de(sc, chan);
}
