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
	/* struct rtw89_fw_txpwr_track_cfg: rows of the TXPWR_TRK element */
	const int8_t	(*txpwr_trk[RTW89_FW_TXPWR_TRK_TYPE_NR])
			    [DELTA_SWINGIDX_SIZE];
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

struct rtwb_tx_addr_info {		/* struct rtw89_pci_tx_addr_info_32 */
	uint16_t	length;
	uint16_t	option;
	uint32_t	dma;
} __packed;

#define RTWB_TXWD_BODY_SIZE	24	/* struct rtw89_txwd_body */
#define RTWB_TXWD_INFO_SIZE	24	/* struct rtw89_txwd_info */
#define RTWB_TXWP_INFO_SIZE	8	/* struct rtw89_pci_tx_wp_info */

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

/*
 * TX WD page (struct rtw89_pci_tx_wd): the WD body, WD info, WP info and
 * address info of one frame, RTW89_PCI_TXWD_PAGE_SIZE bytes in the ring's
 * WD pool. A page goes back to the free list once its BD has been
 * reclaimed (it is no longer `busy') and the firmware has released the
 * frame with a release report (m is NULL).
 */
#define RTWB_TXWD_PAGE_SIZE	128	/* RTW89_PCI_TXWD_PAGE_SIZE */
#define RTWB_TX_MAXSIZE		RTWB_RX_BUF_SIZE

struct rtwb_tx_wd {
	struct mbuf		*m;
	struct ieee80211_node	*ni;
	bus_dmamap_t		map;
	uint16_t		len;
	int			busy;	/* on rtw89's busy_pages list */
};

/*
 * TX ring (struct rtw89_pci_tx_ring). Data rings carry WD pages; the WD
 * of the frame in BD i is bd_wd[i]. The firmware command ring (CH12)
 * uses fixed buffer slots instead (sc_h2c_buf).
 */
struct rtwb_tx_ring {
	const struct rtwb_ch_regs *regs;
	uint32_t	bdram_val;
	struct rtwb_tx_bd *bd;
	bus_addr_t	bd_pa;
	bus_size_t	bd_off;		/* offset in the TX BD pool */
	int		wp;		/* next BD the host fills */
	int		rp;		/* next BD the hardware completes */

	struct rtwb_dmamem wd_pool;
	struct rtwb_tx_wd *wd;		/* RTW89_PCI_TXWD_NUM_MAX pages */
	uint16_t	*free_wd;	/* FIFO of free pages */
	int		free_head;
	int		free_num;	/* wd_ring->curr_num */
	uint16_t	bd_wd[RTWB_TXBD_NUM];
};

/*
 * TX descriptor information (struct rtw89_tx_desc_info), the fields
 * rtw89_core_fill_txdesc uses for frames without hardware encryption.
 */
struct rtwb_tx_desc_info {
	uint16_t	pkt_size;
	uint8_t		mac_id;
	uint8_t		qsel;
	uint8_t		ch_dma;
	uint8_t		hdr_llc_len;
	uint8_t		is_bmc;
	uint8_t		en_wd_info;
	uint8_t		wd_page;
	uint8_t		use_rate;
	uint8_t		dis_data_fb;
	uint8_t		tid_indicate;
	uint8_t		agg_en;
	uint8_t		bk;
	uint8_t		ampdu_density;
	uint8_t		ampdu_num;
	uint16_t	data_rate;
	uint16_t	data_retry_lowest_rate;
	uint16_t	seq;
	uint8_t		hw_ssn_sel;
	uint8_t		hw_seq_mode;
	uint8_t		port;
	uint8_t		stbc;
	uint8_t		ldpc;
	uint8_t		sec_en;		/* hardware encrypts */
	uint8_t		sec_type;	/* RTW89_SEC_KEY_TYPE_* */
	uint8_t		sec_cam_idx;
	uint8_t		a_ctrl_bsr;	/* hardware fills the HE BSR A-Control */
};

struct rtwb_rx_data {
	struct mbuf	*m;
	bus_dmamap_t	map;
};

/*
 * Receive descriptor, the fields rtw89_core_query_rxdesc fills on AX
 * chips (struct rtw89_rx_desc_info).
 */
struct rtwb_rx_desc_info {
	uint16_t	pkt_size;
	uint8_t		pkt_type;	/* RTW89_CORE_RX_TYPE_* */
	uint8_t		drv_info_size;
	int		long_rxdesc;
	int		mac_info_valid;
	uint16_t	data_rate;
	uint8_t		gi_ltf;
	uint8_t		bw;
	uint32_t	free_run_cnt;
	uint8_t		user_id;
	int		sr_en;
	uint8_t		ppdu_cnt;
	uint8_t		ppdu_type;
	int		icv_err;
	int		crc32_err;
	int		hw_dec;
	int		sw_dec;
	int		addr1_match;
	int		ampdu;
	uint8_t		frame_type;
	uint8_t		rx_pl_id;
	int		addr_cam_valid;
	uint8_t		addr_cam_id;
	uint8_t		sec_cam_id;
	uint8_t		sec_type;
	uint8_t		mac_id;
	uint16_t	offset;		/* of the payload, from the buffer start */
	uint16_t	rxd_len;
	int		ready;
};

#define RTWB_RXD_SHORT_SIZE	16	/* struct rtw89_rxdesc_short */
#define RTWB_RXD_LONG_SIZE	32	/* struct rtw89_rxdesc_long */

/*
 * RX ring (struct rtw89_pci_rx_ring). `wp' is the next BD the host
 * processes; the hardware owns the BDs from its read index up to there.
 * A frame spanning several BDs is assembled in deliver_m (rtw89's
 * "diliver_skb").
 */
struct rtwb_rx_ring {
	const struct rtwb_ch_regs *regs;
	struct rtwb_rx_bd *bd;
	bus_addr_t	bd_pa;
	bus_size_t	bd_off;		/* offset in the RX BD pool */
	int		wp;
	int		rp;
	struct mbuf	*deliver_m;
	struct rtwb_rx_desc_info deliver_desc;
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

/*
 * Current channel (struct rtw89_chan, the fields used so far). Until a
 * channel is set it holds rtw89's default chandef: 2 GHz channel 1, 20 MHz
 * (rtw89_get_default_chandef).
 */
struct rtwb_chan {
	uint8_t		channel;	/* center channel */
	uint8_t		primary_channel;
	uint8_t		band_type;	/* enum rtw89_band */
	uint8_t		band_width;	/* enum rtw89_bandwidth */
	/* Derived by rtwb_chan_create (rtw89_chan_create). */
	uint32_t	freq;		/* center frequency, MHz */
	uint8_t		subband_type;	/* enum rtw89_subband */
	uint8_t		tx_comp_band;	/* enum rtw89_tx_comp_band */
	uint8_t		pri_ch_idx;	/* enum rtw89_sc_offset */
	uint8_t		pri_sb_idx;
	uint8_t		rfsi_band;	/* enum rtw89_rfsi_ctrl_band */
};

/*
 * The interface's firmware role (struct rtw89_vif_link, the fields used).
 * There is a single vif: MAC ID 0 on port 0 of MAC/PHY 0, as rtw89
 * allocates them for its first interface.
 */
#define RTWB_SEC_CAM_IN_ADDR_CAM	7	/* RTW89_SEC_CAM_IN_ADDR_CAM */
#define RTWB_SN_MASK		0xfff	/* IEEE80211_SN_MASK */

struct rtwb_addr_cam_entry {		/* struct rtw89_addr_cam_entry */
	uint8_t		addr_cam_idx;
	uint8_t		offset;
	uint8_t		len;
	int		valid;
	uint8_t		sec_ent_mode;
	uint8_t		bssid_cam_idx;
	/* The keys of the entry: security CAM entries and key IDs. */
	uint8_t		sec_cam_map;	/* valid sec_ent[] */
	uint8_t		sec_ent_keyid[RTWB_SEC_CAM_IN_ADDR_CAM];
	uint8_t		sec_ent[RTWB_SEC_CAM_IN_ADDR_CAM];
};

struct rtwb_bssid_cam_entry {		/* struct rtw89_bssid_cam_entry */
	uint8_t		bssid[ETHER_ADDR_LEN];
	uint8_t		phy_idx;
	uint8_t		bssid_cam_idx;
	uint8_t		offset;
	uint8_t		len;
	int		valid;
};

struct rtwb_vif {
	uint8_t		mac_id;
	uint8_t		port;
	uint8_t		mac_idx;
	uint8_t		phy_idx;
	uint8_t		wifi_role;	/* enum rtw89_wifi_role */
	uint8_t		net_type;	/* enum rtw89_net_type */
	uint8_t		self_role;	/* enum rtw89_self_role */
	uint8_t		mac_addr[ETHER_ADDR_LEN];
	uint8_t		bssid[ETHER_ADDR_LEN];
	uint8_t		trigger;	/* HE trigger frames: bss_conf->he_support */
	uint8_t		bss_color;	/* bss_conf->he_bss_color.color */
	uint8_t		def_tri_idx;	/* UL TB TX shape at association */
	uint8_t		dyn_tb_bedge_en; /* UL TB band edge control */
	uint16_t	aid;		/* vif->cfg.aid */
	uint16_t	beacon_int;	/* bss_conf->beacon_int, TU; 0: none */
	uint8_t		dtim_period;	/* bss_conf->dtim_period */
	uint8_t		last_a_ctrl;	/* a_ctrl_bsr of the last data frame */
	struct rtwb_addr_cam_entry addr_cam;
	struct rtwb_bssid_cam_entry bssid_cam;
};

/*
 * Rate adaptation parameters handed to the firmware (struct rtw89_ra_info,
 * the fields the AX RA H2C carries).
 */
struct rtwb_ra_info {
	uint8_t		is_dis_ra;
	uint8_t		mode_ctrl;	/* RTW89_RA_MODE_* */
	uint8_t		bw_cap;		/* enum rtw89_bandwidth */
	uint8_t		macid;
	uint8_t		dcm_cap;
	uint8_t		er_cap;
	uint8_t		init_rate_lv;
	uint8_t		upd_all;
	uint8_t		en_sgi;
	uint8_t		ldpc_cap;
	uint8_t		stbc_cap;
	uint8_t		ss_num;
	uint8_t		giltf;
	uint8_t		upd_bw_nss_mask;
	uint8_t		upd_mask;
	uint64_t	ra_mask;
	uint8_t		fix_giltf_en;
	uint8_t		fix_giltf;
	uint8_t		partial_bw_er;
	uint8_t		band;
	/* CSI rate control, when the AP is a beamformer */
	uint8_t		fixed_csi_rate_en;
	uint8_t		ra_csi_rate_en;
	uint8_t		cr_tbl_sel;
	uint8_t		band_num;
	uint8_t		csi_bw;
	uint8_t		csi_gi_ltf;
	uint8_t		csi_mcs_ss_idx;
	uint8_t		csi_mode;
};

/* rtw8852b_chip_info.max_amsdu_limit: the largest A-MSDU rtw89 sends */
#define RTWB_MAX_AMSDU_LIMIT	5000
/* Leading space of an A-MSDU's buffer: CCMP header and HT Control */
#define RTWB_AMSDU_HEADROOM	16

/* What the firmware's RA status report says about our TX rate. */
struct rtwb_ra_report {
	int		valid;
	uint8_t		mode;		/* RTW89_RA_RPT_MODE_* */
	uint8_t		mcs;		/* legacy: hw rate; else mcs */
	uint8_t		nss;		/* 1..4, HT/VHT/HE */
	uint8_t		bw;		/* enum rtw89_bandwidth */
	uint8_t		gi_ltf;		/* RTW89_GILTF_* (SGI when nonzero) */
	uint8_t		might_fallback_legacy;	/* MCS 0-2 or legacy */
	uint16_t	hw_rate;	/* RTW89_HW_RATE_MASK_MOD/VAL */
};

/* An RX BA CAM entry (struct rtw89_ba_cam_entry); bacam_num of them. */
#define RTWB_BACAM_NUM		2
struct rtwb_ba_cam_entry {
	int		used;		/* in rtw89_cam_info::ba_cam_map */
	uint8_t		tid;
};

/*
 * The AP a station is connected to (struct rtw89_sta_link, the fields
 * used). As in rtw89, a station's link shares the vif's MAC ID. The AP's
 * capabilities are read from net80211's ic_bss node when needed.
 */
/*
 * HE capability and operation bits (include/linux/ieee80211-he.h) that
 * net80211 does not define.
 */
#define RTWB_HE_PHY1_LDPC_CODING_IN_PAYLOAD	0x20	/* phy_cap[1] */
#define RTWB_HE_PHY2_STBC_RX_UNDER_80MHZ	0x08	/* phy_cap[2] */
#define RTWB_HE_PHY3_DCM_MAX_CONST_RX_16_QAM	0x18	/* phy_cap[3] */
#define RTWB_HE_PHY3_SU_BEAMFORMER		0x80	/* phy_cap[3] */
#define RTWB_HE_PHY4_MU_BEAMFORMER		0x02	/* phy_cap[4] */
#define RTWB_HE_PHY5_BFEE_NUM_SND_DIM_UNDER_80MHZ 0x07	/* phy_cap[5] */
#define RTWB_HE_PHY6_PARTIAL_BW_EXT_RANGE	0x20	/* phy_cap[6] */
#define RTWB_HE_PHY6_PPE_THRESHOLD_PRESENT	0x80	/* phy_cap[6] */
#define RTWB_HE_PHY8_DCM_MAX_RU_484		0x40	/* phy_cap[8] */
#define RTWB_HE_PHY8_DCM_MAX_RU_996		0x80	/* phy_cap[8] */
#define RTWB_HE_PHY9_NOMINAL_PKT_PADDING_MASK	0xc0	/* phy_cap[9] */
#define RTWB_HE_PHY9_NOMINAL_PKT_PADDING_SHIFT	6
/* Element ID Extension of the MU EDCA Parameter Set (802.11ax) */
#define RTWB_ELEMID_EXT_MU_EDCA			38
/* HE Operation parameters, as a little-endian 32-bit word */
#define RTWB_HE_OPER_ER_SU_DISABLE		0x00010000
#define RTWB_HE_OPER_BSS_COLOR_MASK		0x3f000000
#define RTWB_HE_OPER_BSS_COLOR_SHIFT		24
/* PPE Thresholds field (IEEE80211_PPE_THRES_*) */
#define RTWB_HE_PPE_THRES_NSS_MASK		0x07
#define RTWB_HE_PPE_THRES_RU_INDEX_MASK		0x78
#define RTWB_HE_PPE_THRES_RU_INDEX_SHIFT	3
#define RTWB_HE_PPE_THRES_INFO_PPET_SIZE	3
#define RTWB_HE_PPE_THRES_MAX_LEN		25

static inline u_int
rtwb_hweight8(uint8_t v)
{
	return __builtin_popcount(v);
}

struct rtwb_sta {
	int		added;		/* sta_add done (net80211 AUTH) */
	int		assoc;		/* rtw89_assoc_link_set */
	uint8_t		mac_id;
	/*
	 * What mac80211 keeps in the link_sta: the AP's capabilities as
	 * far as both sides support them (see rtwb_sta_set_caps).
	 */
	uint8_t		ht;		/* ht_cap.ht_supported */
	uint8_t		vht;		/* vht_cap.vht_supported */
	uint16_t	ht_cap;		/* ht_cap.cap, IEEE80211_HTCAP_* */
	uint8_t		ht_rx_mask[4];	/* ht_cap.mcs.rx_mask */
	uint32_t	vht_cap;	/* vht_cap.cap, IEEE80211_VHTCAP_* */
	uint16_t	vht_rx_mcs_map;	/* vht_cap.vht_mcs.rx_mcs_map */
	uint8_t		he;		/* he_cap.has_he */
	uint8_t		he_phy_cap[IEEE80211_HE_PHY_CAPS_LEN];
	uint16_t	he_rx_mcs_80;	/* he_mcs_nss_supp.rx_mcs_80 */
	uint8_t		he_ppe_thres[RTWB_HE_PPE_THRES_MAX_LEN];
	uint8_t		er_cap;		/* rtw89_sta_link_can_er */
	uint8_t		rx_nss;
	/*
	 * The AP's MU EDCA Parameter Set, by EDCA_AC_*: AIFSN, ECWmin/max,
	 * MU EDCA timer. mu_edca_count is its parameter set count, -1
	 * without one (mac80211's mu_edca_last_param_set).
	 */
	int8_t		mu_edca_count;
	uint8_t		mu_edca[EDCA_NUM_AC][3];
	uint32_t	htc_template;	/* HE HT-Control field, LE; 0: CAS */
	/* TX A-MSDU limits (mac80211's, see rtwb_tx_amsdu) */
	uint16_t	max_amsdu_len;	/* agg.max_amsdu_len: the AP's MPDU size */
	uint16_t	max_rc_amsdu_len; /* rtw89 get_max_amsdu_len; 0: none */
	uint8_t		max_amsdu_subframes; /* the AP's limit; 0: none */
	uint16_t	amsdu_tidmask;	/* TX BA agreements allowing A-MSDU */
	uint16_t	supp_rates;	/* supp_rates[band] (rtwb_rate_bitmap) */
	uint32_t	avg_rssi;	/* ewma_rssi internal value, see rtwb_rx.c */
	uint32_t	avg_snr;	/* ewma_snr internal value (statistics) */
	uint32_t	avg_signal;	/* mac80211's average -dBm (statistics) */
	unsigned long	prev_rssi;	/* avg_rssi at the last coex update */
	uint16_t	rx_hw_rate;	/* data_rate of the last frame received */
	struct rtwb_ra_info ra;
	struct rtwb_ra_report ra_report;
	struct rtwb_ba_cam_entry ba_cam[RTWB_BACAM_NUM];
	/* TX Block Ack agreements: rtwsta->ampdu_map, ampdu_params */
	uint16_t	ampdu_map;
	uint16_t	ampdu_agg_num[IEEE80211_NUM_TID];
	/* rtwvif_link->general_pkt_list: PS-Poll, null, QoS null */
	uint8_t		general_pkt[3];
	int		general_pkt_num;
	/* rtwsta->tid_rx_stats (rtwb_rx_pn_valid); RTWB_SN_MASK: none */
	uint8_t		rx_pn_started;	/* TIDs with an RX BA session */
	int64_t		rx_last_pn[IEEE80211_NUM_TID];
	uint16_t	rx_last_sn[IEEE80211_NUM_TID];
};

/*
 * Firmware scan offload (rtwb_scan.c). One scan list element
 * (struct rtw89_mac_chinfo_ax; transmit power is never configured).
 */
struct rtwb_mac_chinfo {
	uint8_t		period;
	uint8_t		dwell_time;
	uint8_t		central_ch;
	uint8_t		pri_ch;
	uint8_t		bw;
	uint8_t		notify_action;
	uint8_t		num_pkt;
	uint8_t		tx_pkt;
	uint8_t		pause_data;
	uint8_t		ch_band;
	uint8_t		probe_id;
	uint8_t		dfs_ch;
	uint8_t		tx_null;
	uint8_t		rand_seq_num;
	uint8_t		pkt_id[RTW89_SCANOFLD_MAX_SSID];
};

#define RTWB_SCAN_NBANDS	2	/* RTW89_BAND_2G, RTW89_BAND_5G */
#define RTWB_SCAN_CHAN_MAX	64	/* more than the 2 and 5 GHz channels */

/*
 * struct rtw89_hw_scan_info, with the parts of the scan request
 * (struct cfg80211_scan_request) net80211 determines: at most one SSID,
 * the desired ESSID, probed for on active scans.
 */
struct rtwb_hw_scan_info {
	int		scanning;	/* rtwdev->scanning */
	int		scanning_vif;	/* scanning_vif != NULL */
	int		abort;
	uint8_t		seq;		/* scan offload requests received */
	struct rtwb_chan op_chan;
	uint8_t		wildcard_pkt_id[RTWB_SCAN_NBANDS];
	uint8_t		pkt_list[RTWB_SCAN_NBANDS];	/* SSID probe pkt id */
	struct rtwb_mac_chinfo chan_list[RTWB_SCAN_CHAN_MAX];
	int		chan_num;	/* chan_list[chan_next..chan_num) */
	int		chan_next;
	int		n_ssids;	/* req->n_ssids */
	uint8_t		ssid[IEEE80211_NWID_LEN];
	uint8_t		ssid_len;
};

/* The scan request count stamped on a queued scan event (attr->scan_seq). */
#define RTWB_C2H_SCAN_SEQ(m)	((uint8_t)(u_long)(m)->m_pkthdr.ph_cookie)

/* struct rtw89_wait_info, for rtwdev->mac.fw_ofld_wait */
struct rtwb_wait_info {
	u_int		cond;		/* RTW89_WAIT_COND_IDLE: no waiter */
	int		done;
	int		err;		/* rtw89_completion_data.err */
};

struct rtwb_chan_rcd {			/* struct rtw89_chan_rcd */
	uint8_t		prev_primary_channel;
	uint8_t		prev_band_type;
	int		band_changed;
};

/*
 * Dynamic mechanism state (rtwb_dm.c). Only PHY_0 exists (no DBCC), so the
 * per-BB contexts of rtw89 (struct rtw89_bb_ctx) are single members here.
 */
struct rtwb_phy_stat {			/* struct rtw89_phy_stat */
	unsigned long	avg_thermal[RTWB_RF_PATH_NUM];	/* ewma_thermal */
	uint8_t		last_thermal_max;
};

struct rtwb_phy_ch_info {		/* struct rtw89_phy_ch_info */
	uint8_t		rssi_min;	/* raw RSSI (dBm + 110) << 1 */
	uint8_t		rssi_min_macid;
};

struct rtwb_env_monitor_info {		/* struct rtw89_env_monitor_info */
	int		ccx_manual_ctrl;
	int		ccx_ongoing;
	uint8_t		ccx_rac_lv;
	uint16_t	ccx_period;
	uint8_t		ccx_unit_idx;
	uint8_t		ifs_clm_app;
	uint16_t	ifs_clm_mntr_time;
	uint16_t	ifs_clm_th_l[RTW89_IFS_CLM_NUM];
	uint16_t	ifs_clm_th_h[RTW89_IFS_CLM_NUM];
	/* IFS-CLM results */
	uint16_t	ifs_clm_cckfa;
	uint16_t	ifs_clm_ofdmfa;
	uint16_t	ifs_clm_cck_fa_permil;
	uint16_t	ifs_clm_ofdm_fa_permil;
};

struct rtwb_agc_gaincode_set {		/* struct rtw89_agc_gaincode_set */
	uint8_t		lna_idx;
	uint8_t		tia_idx;
	uint8_t		rxb_idx;
};

struct rtwb_dig_info {			/* struct rtw89_dig_info */
	struct rtwb_agc_gaincode_set cur_gaincode;
	struct rtwb_agc_gaincode_set force_gaincode;
	int		bypass_dig;
	int		pause_dig;
	int		force_gaincode_idx_en;
	int		dyn_pd_th_en;
	int		is_linked_pre;
	uint8_t		dyn_igi_max;
	uint8_t		dyn_igi_min;
	uint8_t		dyn_pd_th_max;
	uint8_t		dyn_pd_max_cnt;
	uint8_t		pd_low_th_ofst;
	uint8_t		igi_rssi;
	uint8_t		igi_fa_rssi;
	uint8_t		fa_rssi_ofst;
	int		noisy_lv;	/* RTW89_DIG_NOISY_LEVEL* */
	uint8_t		igi_rssi_th[IGI_RSSI_TH_NUM];
	uint16_t	fa_th[FA_TH_NUM];
	uint32_t	bak_dig;
};

struct rtwb_edcca_bak {			/* struct rtw89_edcca_bak */
	uint8_t		a;
	uint8_t		p;
	uint8_t		ppdu;
	uint8_t		th_old;
};

struct rtwb_cfo_tracking_info {		/* struct rtw89_cfo_tracking_info */
	uint8_t		crystal_cap_default;
	uint8_t		crystal_cap;
	uint8_t		def_x_cap;
	uint8_t		x_cap_ub;
	uint8_t		x_cap_lb;
	int8_t		x_cap_ofst;
	int		is_adjust;
	int		divergence_lock_en;
	uint8_t		lock_cnt;
	uint8_t		rtw89_multi_cfo_mode;
	int		apply_compensation;
	int32_t		residual_cfo_acc;
	uint16_t	cfo_timer_ms;
	int		cfo_trig_by_timer_en;
	uint8_t		phy_cfo_trk_cnt;
	uint8_t		phy_cfo_status;
	uint8_t		cfo_ul_ofdma_acc_mode;
	/* RX samples (rtw89_phy_cfo_parse), at splnet */
	int32_t		cfo_tail[CFO_TRACK_MAX_USER];
	uint16_t	cfo_cnt[CFO_TRACK_MAX_USER];
	uint32_t	packet_count;
	uint32_t	packet_count_pre;
	int32_t		cfo_avg_pre;
	int32_t		pre_cfo_avg[CFO_TRACK_MAX_USER];
	int32_t		cfo_avg[CFO_TRACK_MAX_USER];
	int32_t		dcfo_avg;
	int32_t		dcfo_avg_pre;
};

struct rtwb_phy_ul_tb_info {		/* struct rtw89_phy_ul_tb_info */
	int		dyn_tb_tri_en;
	uint8_t		def_if_bandedge;
};

/* Efuse RX gain calibration (struct rtw89_phy_efuse_gain, AX fields). */
struct rtwb_phy_efuse_gain {
	int		offset_valid;
	int		comp_valid;
	int8_t		offset[RTWB_RF_PATH_NUM][RTW89_GAIN_OFFSET_NR];
	int8_t		offset_base;	/* PHY_0, S(8, 4) */
	int8_t		rssi_base;	/* PHY_0, S(8, 4) */
	int8_t		comp[RTWB_RF_PATH_NUM][RTW89_SUBBAND_NR];
};

/* Efuse RF trims (struct rtw89_power_trim_info, the 8852B fields). */
struct rtwb_power_trim_info {
	int		pg_thermal_trim;
	int		pg_pa_bias_trim;
	uint8_t		thermal_trim[RTWB_RF_PATH_NUM];
	uint8_t		pa_bias_trim[RTWB_RF_PATH_NUM];
};

/* RF calibration state (rtwb_rfk.c). */
struct rtwb_dack_info {			/* struct rtw89_dack_info */
	int		dack_done;
	uint8_t		msbk_d[RTW89_DACK_PATH_NR][RTW89_DACK_IDX_NR]
			    [RTW89_DACK_MSBK_NR];
	uint8_t		dadck_d[RTW89_DACK_PATH_NR][RTW89_DACK_IDX_NR];
	uint16_t	addck_d[RTW89_DACK_PATH_NR][RTW89_DACK_IDX_NR];
	uint16_t	biask_d[RTW89_DACK_PATH_NR][RTW89_DACK_IDX_NR];
	uint32_t	dack_cnt;
	int		addck_timeout[RTW89_DACK_PATH_NR];
	int		dadck_timeout[RTW89_DACK_PATH_NR];
	int		msbk_timeout[RTW89_DACK_PATH_NR];
};

/* RFK records of the channels last calibrated (struct rtw89_rfk_mcc_info). */
struct rtwb_rfk_mcc_info {
	uint8_t		ch[__RTW89_RFK_CHS_NR_V0];
	uint8_t		band[__RTW89_RFK_CHS_NR_V0];
	uint8_t		table_idx;
};

/*
 * IQ imbalance and LO leakage calibration state (struct rtw89_iqk_info,
 * the fields rtw8852b_rfk.c uses).
 */
struct rtwb_iqk_info {
	int		lok_cor_fail[RTW89_IQK_CHS_NR][RTW89_IQK_PATH_NR];
	int		lok_fin_fail[RTW89_IQK_CHS_NR][RTW89_IQK_PATH_NR];
	int		iqk_tx_fail[RTW89_IQK_CHS_NR][RTW89_IQK_PATH_NR];
	int		iqk_rx_fail[RTW89_IQK_CHS_NR][RTW89_IQK_PATH_NR];
	uint32_t	iqk_fail_cnt;
	int		is_iqk_init;
	uint8_t		iqk_band[RTW89_IQK_PATH_NR];
	uint8_t		iqk_ch[RTW89_IQK_PATH_NR];
	uint8_t		iqk_bw[RTW89_IQK_PATH_NR];
	uint8_t		iqk_times;
	uint8_t		version;
	uint32_t	nb_txcfir[RTW89_IQK_PATH_NR];
	uint32_t	nb_rxcfir[RTW89_IQK_PATH_NR];
	uint32_t	bp_txkresult[RTW89_IQK_PATH_NR];
	uint32_t	bp_rxkresult[RTW89_IQK_PATH_NR];
	uint32_t	bp_iqkenable[RTW89_IQK_PATH_NR];
	int		is_wb_txiqk[RTW89_IQK_PATH_NR];
	int		is_wb_rxiqk[RTW89_IQK_PATH_NR];
	int		is_nbiqk;
	uint32_t	syn1to2;
	uint8_t		iqk_mcc_ch[RTW89_IQK_CHS_NR][RTW89_IQK_PATH_NR];
	uint8_t		iqk_table_idx[RTW89_IQK_PATH_NR];
	uint32_t	lok_idac[RTW89_IQK_CHS_NR][RTW89_IQK_PATH_NR];
	uint32_t	lok_vbuf[RTW89_IQK_CHS_NR][RTW89_IQK_PATH_NR];
};

struct rtwb_dpk_bkup_para {		/* struct rtw89_dpk_bkup_para */
	uint8_t		band;		/* enum rtw89_band */
	uint8_t		bw;		/* enum rtw89_bandwidth */
	uint8_t		ch;
	int		path_ok;
	uint8_t		txagc_dpk;
	uint8_t		ther_dpk;
	uint8_t		gs;
	uint16_t	pwsf;
};

struct rtwb_dpk_info {			/* struct rtw89_dpk_info */
	int		is_dpk_enable;
	int		is_dpk_reload_en;
	uint8_t		dpk_gs[RTW89_PHY_NUM];
	uint16_t	dc_i[RTW89_DPK_RF_PATH][RTW89_DPK_BKUP_NUM];
	uint16_t	dc_q[RTW89_DPK_RF_PATH][RTW89_DPK_BKUP_NUM];
	uint8_t		corr_val[RTW89_DPK_RF_PATH][RTW89_DPK_BKUP_NUM];
	uint8_t		corr_idx[RTW89_DPK_RF_PATH][RTW89_DPK_BKUP_NUM];
	uint8_t		cur_idx[RTW89_DPK_RF_PATH];
	struct rtwb_dpk_bkup_para bp[RTW89_DPK_RF_PATH][RTW89_DPK_BKUP_NUM];
};

/*
 * struct rtw89_tssi_info, the fields the 8852B uses. The alignment
 * results are kept for the lifetime of the device, as in rtw89.
 */
struct rtwb_tssi_info {
	uint8_t		thermal[RF_PATH_MAX];
	int8_t		tssi_trim[RF_PATH_MAX][TSSI_TRIM_CH_GROUP_NUM];
	int8_t		tssi_cck[RF_PATH_MAX][TSSI_CCK_CH_GROUP_NUM];
	int8_t		tssi_mcs[RF_PATH_MAX][TSSI_MCS_CH_GROUP_NUM];
	int		check_backup_aligmk[RF_PATH_MAX][TSSI_MAX_CH_NUM];
	uint32_t	alignment_backup_by_ch[RF_PATH_MAX][TSSI_MAX_CH_NUM]
			    [TSSI_ALIMK_VALUE_NUM];
	uint32_t	alignment_value[RF_PATH_MAX][TSSI_ALIMK_MAX]
			    [TSSI_ALIMK_VALUE_NUM];
	int		alignment_done[RF_PATH_MAX][TSSI_ALIMK_MAX];
};

struct rtwb_rfk {
	struct rtwb_dack_info dack;
	struct rtwb_rfk_mcc_info mcc;
	struct rtwb_iqk_info iqk;
	struct rtwb_dpk_info dpk;
	struct rtwb_tssi_info tssi;
	int		is_tssi_mode[RTWB_RF_PATH_NUM];
};

/*
 * Wi-Fi/BT coexistence state (struct rtw89_btc, the fields used so far;
 * rtwb_coex.c).
 */
struct rtwb_btc_ant_info {		/* struct rtw89_btc_ant_info */
	uint8_t		type;		/* shared, dedicated */
	uint8_t		num;
	uint8_t		isolation;
	uint8_t		single_pos;
	uint8_t		diversity;
	uint8_t		btg_pos;
	uint8_t		stream_cnt;
};

struct rtwb_btc_module {		/* struct rtw89_btc_module */
	struct rtwb_btc_ant_info ant;
	uint8_t		rfe_type;
	uint8_t		kt_ver;
	uint8_t		kt_ver_adie;
	uint8_t		bt_solo;
	uint8_t		bt0_pos;	/* BTC_BT_* */
	uint8_t		bt0_sw_type;
	uint8_t		wa_type;
};

struct rtwb_btc_wl_rlink {		/* struct rtw89_btc_wl_rlink */
	uint8_t		connected;
	uint8_t		pid;
	uint8_t		phy;
	uint8_t		noa;
	uint8_t		rf_band;
	uint8_t		active;
	uint8_t		client_ps;
	uint8_t		bw;
	uint8_t		role;
	uint8_t		ch;
	uint8_t		mode;		/* BIT(BTC_WL_MODE_*) */
	uint32_t	noa_dur;
};

struct rtwb_btc_wl_role_info {		/* struct rtw89_btc_wl_role_info_v2 */
	struct rtwb_btc_wl_rlink rlink[RTW89_PORT_NUM];
	uint32_t	role_map;
	uint8_t		connect_cnt;
	uint8_t		link_mode;	/* BTC_WLINK_* */
	uint8_t		link_mode_chg;
	uint8_t		pta_req_band;
	uint32_t	mrole_type;
	uint32_t	mrole_noa_duration;
	uint8_t		dbcc_en;
	uint8_t		dbcc_chg;
	uint8_t		dbcc_2g_phy;
};

struct rtwb_btc_wl_rfk_info {		/* struct rtw89_btc_wl_rfk_info */
	uint8_t		state;		/* BTC_WRFK_* */
	uint8_t		path_map;
	uint8_t		phy_map;
	uint8_t		band;
	uint8_t		type;
	uint8_t		con_rfk;	/* RFK of a channel switch running */
};

/* Per-role link record (struct rtw89_btc_wl_link_info, the fields used). */
struct rtwb_btc_wl_link_info {
	uint8_t		role;		/* enum rtw89_wifi_role */
	uint8_t		phy;
	uint8_t		pid;		/* port */
	uint8_t		active;
	uint8_t		connected;	/* MLME_* */
	uint8_t		mode;		/* BIT(BTC_WL_MODE_*) */
	uint8_t		band;
	uint8_t		ch;
	uint8_t		bw;
	uint32_t	tx_time;	/* backed up while the TX limit is on */
	uint8_t		tx_retry;
	/* rtw89_btc_ntfy_wl_sta */
	uint8_t		rssi;		/* stat.rssi: dBm + 110 */
	uint8_t		rssi_state[BTC_WL_RSSI_THMAX];	/* BTC_RSSI_ST_* */
	uint8_t		busy;
	uint8_t		dir;		/* RTW89_TFC_UL/DL */
};

struct rtwb_btc_wl_afh_info {		/* struct rtw89_btc_wl_afh_info */
	uint8_t		en;
	uint8_t		ch;
	uint8_t		bw;
	uint8_t		band;
};

struct rtwb_btc_wl_info {		/* struct rtw89_btc_wl_info */
	/* rlink_info[role][rlink]; PHY_0 is the only rlink without DBCC. */
	struct rtwb_btc_wl_link_info rlink_info[RTW89_PORT_NUM];
	struct rtwb_btc_wl_role_info role_info;
	struct rtwb_btc_wl_rfk_info rfk_info;
	uint8_t		coex_mode;	/* BTC_MODE_* */
	uint8_t		rf_band_map[RTW89_PHY_NUM];
	uint8_t		pta_req_mac;
	/* status.map */
	uint8_t		init_ok;
	uint8_t		rf_off;
	uint8_t		rf_off_pre;
	uint8_t		lps;
	uint8_t		lps_pre;
	uint8_t		busy;
	uint8_t		scan;
	uint8_t		traffic_dir;	/* BIT(RTW89_TFC_UL/DL) */
	uint8_t		rssi_level;	/* 0..BTC_WL_RSSI_THMAX */
	uint8_t		_4way;		/* EAPOL frames sent, act1 pending */
	uint8_t		dhcp;		/* DHCP frames sent, act1 pending */
	uint8_t		transacting;	/* (dis)connecting */
	uint8_t		bg_mode;
	uint8_t		scan_band;	/* scan_info.band[RTW89_PHY_0] */
	uint8_t		scan_phy_map;	/* scan_info.phy_map */
	uint8_t		link_mode_chg;	/* set once, never cleared (rtw89) */
	/* afh_info_last[RTW89_MAC_0][RTW89_BAND_2G] */
	struct rtwb_btc_wl_afh_info afh_info_last;
	uint32_t	scbd;		/* scoreboard bits shown to BT */
	int		scbd_chg;
};

/* struct rtw89_btc_bt_link_info, 2.4 GHz (BT has no 5/6 GHz support here) */
struct rtwb_btc_bt_link_info {
	uint8_t		connect;
	uint8_t		sco_busy;
	uint8_t		acl_busy;
	uint8_t		inq_pag;
	uint8_t		mesh_busy;
	uint8_t		ble_connect;
	uint8_t		cqddr;
	uint8_t		rssi;
	uint8_t		rssi_state[BTC_BT_RSSI_THMAX];
	uint8_t		relink_now;
	uint8_t		role_sw;
	uint8_t		multi_link_now;
	uint8_t		afh_update;
	uint8_t		slave_role;
	uint8_t		tx_3m;
	uint8_t		link_cnt_now;
	uint8_t		link_cnt_last;
	uint8_t		link_cnt_chg;
	/* hfp_desc, hid_desc, a2dp_desc, pan_desc */
	uint8_t		hfp_exist;
	uint8_t		hid_exist;
	uint8_t		hid_type;	/* BTC_HID_* */
	uint8_t		hid_slot_info;
	uint8_t		hid_pair_cnt;
	uint8_t		a2dp_exist;
	uint8_t		a2dp_exist_last;
	uint8_t		a2dp_active;
	uint8_t		a2dp_sink;
	uint8_t		a2dp_bitpool;
	uint8_t		a2dp_play_latency;
	uint16_t	a2dp_vendor_id;
	uint32_t	a2dp_device_name;
	uint32_t	a2dp_flush_time;
	uint8_t		pan_exist;
	uint8_t		pan_active;
};

struct rtwb_btc_bt_info {		/* struct rtw89_btc_bt_info */
	struct rtwb_btc_bt_link_info link_info;
	uint8_t		raw_info[BTC_BTINFO_MAX];
	uint32_t	scbd_c2h;	/* BT scoreboard as reported by firmware */
	uint32_t	scbd_rb;
	uint32_t	scbd;
	uint32_t	ver_info_fw;
	uint32_t	ver_info_fw_coex;
	uint32_t	feature;
	uint8_t		enable_now;
	uint8_t		enable_last;
	uint8_t		run_patch_code;
	uint8_t		mbx_avl;
	uint8_t		whql_test;
	uint8_t		btg_type;
	uint8_t		lna_constrain;
	uint8_t		hi_lna_rx;
	uint8_t		scan_rx_low_pri;
	uint8_t		rf_band_map;
	uint8_t		link_weight[BTC_BT_BMAX];
	uint8_t		inq_pag_now;
	uint8_t		inq;
	uint8_t		pag;
	uint8_t		reinit;
	uint8_t		igno_wl;
	uint8_t		ble_scan_en;
	uint8_t		rssi_level;
};

struct rtwb_btc_gnt {			/* struct rtw89_mac_ax_gnt */
	uint8_t		gnt_bt_sw_en;
	uint8_t		gnt_bt;
	uint8_t		gnt_wl_sw_en;
	uint8_t		gnt_wl;
};

struct rtwb_btc_fbtc_tdma {		/* struct rtw89_btc_fbtc_tdma */
	uint8_t		type;
	uint8_t		rxflctrl;
	uint8_t		txflctrl;
	uint8_t		bind;
	uint8_t		leak_n;
	uint8_t		ext_ctrl;
	uint8_t		rxflctrl_role;
	uint8_t		option_ctrl;
} __packed;

struct rtwb_btc_fbtc_slot {		/* struct rtw89_btc_fbtc_slot, host order */
	uint16_t	dur;
	uint32_t	cxtbl;
	uint16_t	cxtype;
} __packed;

struct rtwb_btc_bind_info {		/* struct rtw89_btc_bind_info */
	uint8_t		rf_band;
	uint8_t		wl_hwb_sel;
	uint8_t		bt_sel;
	uint8_t		wl_link_mode;
	uint8_t		bt_link_weight;
};

struct rtwb_btc_wl_tx_limit_para {	/* struct rtw89_btc_wl_tx_limit_para */
	uint8_t		enable;
	uint32_t	tx_time;
	uint32_t	tx_retry;
};

struct rtwb_btc_dm {			/* struct rtw89_btc_dm */
	struct rtwb_btc_fbtc_tdma tdma;
	struct rtwb_btc_fbtc_tdma tdma_now;
	struct rtwb_btc_fbtc_slot slot[CXST_MAX];
	struct rtwb_btc_fbtc_slot slot_now[CXST_MAX];
	struct rtwb_btc_bind_info tdd_bind;
	struct rtwb_btc_bind_info fdd_bind;
	struct rtwb_btc_gnt gnt_set[RTW89_PHY_NUM];
	struct rtwb_btc_wl_tx_limit_para wl_tx_limit;
	uint32_t	set_ant_path;
	uint32_t	wl_tx_power[RTW89_PHY_NUM];
	uint8_t		run_reason;	/* BTC_RSN_* */
	uint8_t		run_action;	/* BTC_ACT_* */
	uint8_t		wl_only;
	uint8_t		bt_only;
	uint8_t		tdd_en;
	uint8_t		fdd_en;
	uint8_t		out_of_band;
	uint8_t		freerun;
	uint8_t		freerun_chk;
	uint8_t		fddt_train;
	uint8_t		trx_para_level;
	uint8_t		lps_ctrl_scbd;
	uint8_t		lps_ctrl_change;
	uint8_t		tdma_instant_excute;
	uint8_t		tdma_no_sync;	/* error.map.tdma_no_sync */
	uint8_t		tdma_nonsync_cnt; /* cnt_dm[BTC_DCNT_TDMA_NONSYNC] */
	uint8_t		wl_btg_rx;
	uint8_t		wl_btg_rx_rb;
	uint8_t		wl_stb_chg;
	uint8_t		wl_pre_agc;
	uint8_t		wl_pre_agc_rb;
	uint8_t		slot_dur[CXST_MAX];
	uint16_t	e2g_slot_limit;
	uint8_t		bt_rssi;	/* trx_info.bt_rssi */
	uint8_t		bt_profile;	/* trx_info.bt_profile */
};

struct rtwb_btc_ctrl {			/* struct rtw89_btc_ctrl */
	uint8_t		manual;
	uint8_t		igno_bt;
	uint8_t		always_freerun;
	uint8_t		fw_scan;	/* wl_ctrl_info.fw_scan */
};

struct rtwb_btc {
	struct rtwb_btc_module mdinfo;
	struct rtwb_btc_wl_info wl;
	struct rtwb_btc_bt_info bt0;
	struct rtwb_btc_dm dm;
	struct rtwb_btc_ctrl ctrl;
	uint8_t		ant_type;
	uint8_t		btg_pos;
	uint8_t		update_policy_force;
	uint8_t		btc_ctrl_lps;
	uint8_t		state_map;	/* cx.state_map: BTC_W* */
	struct timeout	devinfo_to;	/* rtwdev->coex_bt_devinfo_work */
	struct task	devinfo_task;
	struct timeout	act1_to;	/* rtwdev->coex_act1_work */
	struct task	act1_task;
	/* rtwdev->btc.{eapol,dhcp,icmp}_notify_work */
	struct task	eapol_task;
	struct task	dhcp_task;
	struct task	icmp_task;
	/*
	 * The AP's TX time and retry overrides in the firmware's CMAC table
	 * (struct rtw89_sta_link), set by the TX limit.
	 */
	uint8_t		cctl_tx_time;
	uint8_t		ampdu_max_time;	/* 4 bits */
	uint8_t		cctl_tx_retry_limit;
	uint8_t		data_tx_cnt_lmt; /* 6 bits */
	uint32_t	rpt_en_map;	/* fwinfo.rpt_en_map */
	/* fwinfo.rpt_fbtc_mregval (fcxmreg 2) */
	int		mreg_valid;
	uint8_t		mreg_num;
	uint32_t	mreg_val[CXMREG_MAX_V2];
	uint16_t	policy_type;
	uint16_t	policy_len;
	uint8_t		policy[RTW89_BTC_POLICY_MAXLEN];
};

/*
 * One TXPWR firmware element selected for our RFE type
 * (struct rtw89_txpwr_conf). Entries stay little-endian in the file.
 */
struct rtwb_txpwr_conf {
	uint8_t		rfe_type;
	uint8_t		ent_sz;
	uint32_t	num_ents;
	const uint8_t	*data;		/* NULL: no element taken */
};

/* TXPWR elements rtwb uses, indexing rtwb_txpwr_info::conf[]. */
enum rtwb_txpwr_conf_idx {
	RTWB_TXPWR_BYRATE,
	RTWB_TXPWR_LMT_2GHZ,
	RTWB_TXPWR_LMT_5GHZ,
	RTWB_TXPWR_LMT_RU_2GHZ,
	RTWB_TXPWR_LMT_RU_5GHZ,
	RTWB_TXPWR_TX_SHAPE_LMT,
	RTWB_TXPWR_TX_SHAPE_LMT_RU,
	RTWB_TXPWR_CONF_NUM
};

/*
 * Regulatory mapping of a country (struct rtw89_regd). The TAS/DAG
 * function bits are only consulted by the TAS and antenna gain policies,
 * neither of which applies to the 8852B here (see rtwb_regd.c), so they
 * are not kept.
 */
struct rtwb_regd {
	char		alpha2[3];
	uint8_t		txpwr_regd[RTW89_BAND_NUM];
};

struct rtwb_txpwr_byrate {		/* struct rtw89_txpwr_byrate */
	int8_t		cck[RTW89_RATE_CCK_NUM];
	int8_t		ofdm[RTW89_RATE_OFDM_NUM];
	int8_t		mcs[RTW89_OFDMA_NUM][RTW89_NSS_NUM]
			    [__RTW89_RATE_MCS_NUM];
	int8_t		hedcm[RTW89_OFDMA_NUM][RTW89_NSS_HEDCM_NUM]
			    [RTW89_RATE_HEDCM_NUM];
	int8_t		offset[__RTW89_RATE_OFFSET_NUM];
	int8_t		trap;
};

/*
 * TX power tables and regulatory state: rtw89's rfe_data (filled from the
 * firmware TXPWR elements), rtwdev->byr and rtwdev->regulatory.
 * Allocated by rtwb_fw_recognize_elements, expanded by rtwb_txpwr_init.
 */
struct rtwb_txpwr_info {
	struct rtwb_txpwr_conf conf[RTWB_TXPWR_CONF_NUM];

	/* REGD element: country to regulation map (rtw89_regd_data). */
	struct rtwb_regd *regd_map;
	u_int		regd_nr;

	/* struct rtw89_regulatory_info */
	const struct rtwb_regd *regd;
	int		programmed;	/* country from the efuse */
	int		txpwr_uk_follow_etsi;

	struct rtwb_txpwr_byrate byr[RTW89_BAND_NUM][RTW89_BYR_BW_NUM];
	int8_t		lmt_2ghz[RTW89_2G_BW_NUM][RTW89_NTX_NUM]
			    [RTW89_RS_LMT_NUM][RTW89_BF_NUM][RTW89_REGD_NUM]
			    [RTW89_2G_CH_NUM];
	int8_t		lmt_5ghz[RTW89_5G_BW_NUM][RTW89_NTX_NUM]
			    [RTW89_RS_LMT_NUM][RTW89_BF_NUM][RTW89_REGD_NUM]
			    [RTW89_5G_CH_NUM];
	int8_t		lmt_ru_2ghz[RTW89_RU_NUM][RTW89_NTX_NUM]
			    [RTW89_REGD_NUM][RTW89_2G_CH_NUM];
	int8_t		lmt_ru_5ghz[RTW89_RU_NUM][RTW89_NTX_NUM]
			    [RTW89_REGD_NUM][RTW89_5G_CH_NUM];
	uint8_t		tx_shape_lmt[RTW89_BAND_NUM][RTW89_RS_TX_SHAPE_NUM]
			    [RTW89_REGD_NUM][NUM_OF_RTW89_REG_6GHZ_POWER];
};

/* What the driver has received, for debugging (no rtw89 counterpart). */
/*
 * Unicast data traffic (struct rtw89_traffic_stats, the fields the DM
 * code reads), counted per 2 s track period. rtw89 keeps one for the
 * device and one per vif; with a single station vif they see the same
 * frames, so rtwb keeps one.
 */
struct rtwb_traffic_stats {
	uint64_t	tx_unicast;	/* bytes in this period */
	uint64_t	rx_unicast;
	uint32_t	tx_cnt;		/* frames in this period */
	uint32_t	rx_cnt;
	unsigned long	tx_ewma_tp;	/* DECLARE_EWMA(tp, 10, 2) */
	unsigned long	rx_ewma_tp;
	uint32_t	tx_throughput;	/* Mbps, averaged */
	uint32_t	rx_throughput;
	uint8_t		tx_tfc_lv;	/* RTW89_TFC_* */
	uint8_t		rx_tfc_lv;
	uint32_t	rx_tf_acc;	/* trigger frames for us, this period */
	uint32_t	rx_tf_periodic;	/* and in the last one */
};

struct rtwb_stats {
	uint32_t	intr;
	uint32_t	rx_wifi;	/* 802.11 frames */
	uint32_t	rx_ppdu_sts;	/* PPDU status reports */
	uint32_t	rx_c2h;		/* firmware events */
	uint32_t	rx_other;
	uint32_t	rx_err;		/* dropped by the RX path */
	uint32_t	rx_rdu;		/* RX descriptor unavailable interrupts */
	uint32_t	rx_crc;		/* frames with CRC or ICV errors */
	uint32_t	rx_pn_drop;	/* dropped by rtwb_rx_pn_valid */
	uint32_t	rpp;		/* TX release reports */
	uint32_t	tx_acked;	/* release reports, by status */
	uint32_t	tx_retry_lmt;
	uint32_t	tx_life_time;
	uint32_t	tx_mac_id_drop;
	uint32_t	c2h_rec_ack;
	uint32_t	c2h_done_ack;
	uint32_t	c2h_log;
	uint32_t	c2h_btc;
	uint32_t	c2h_other;	/* events not acted on */
	uint32_t	c2h_drop;	/* received while not running */
	/*
	 * Link statistics (rtw89 keeps similar ones for debugfs): data
	 * frames addressed to us by rate (VHT and HE MCS of 1 or 2
	 * streams, HT, legacy), short GI, and MPDUs per received PPDU (log2
	 * bins: 1, 2-3, 4-7, ..., 64 and more); HE trigger frames from the
	 * BSS, and those of them (Basic, MU-BAR) that address us.
	 */
	uint32_t	rx_vht[2][10];
	uint32_t	rx_he[2][12];
	uint32_t	rx_tf_bss;
	uint32_t	rx_tf_us;
	uint32_t	rx_ht;
	uint32_t	rx_legacy;
	uint32_t	rx_sgi;
	uint32_t	rx_ampdu_hist[8];
	uint16_t	rx_ppdu_frames;	/* data frames of the current PPDU */
	/*
	 * Protected frames to and from the BSS, by who en/decrypted them:
	 * the hardware or net80211.
	 */
	uint32_t	rx_hwdec;
	uint32_t	rx_swdec;
	uint32_t	tx_hwenc;
	uint32_t	tx_swenc;
	uint32_t	tx_amsdu;	/* A-MSDUs built (rtwb_tx_amsdu) */
	uint32_t	tx_amsdu_msdu;	/* the MSDUs in them */
};

/*
 * SAR limits from the platform's ACPI tables (struct rtw89_sar_cfg_acpi
 * and its parts), in units of 1/8 dBm (TXPWR_FACTOR_OF_RTW89_ACPI_SAR).
 */
struct rtwb_sar_entry {			/* rtw89_sar_entry_from_acpi */
	int16_t		v[NUM_OF_RTW89_ACPI_SAR_SUBBAND]
			    [NUM_OF_RTW89_ACPI_SAR_RF_PATH];
};

struct rtwb_sar_table {			/* rtw89_sar_table_from_acpi */
	struct rtwb_sar_entry entries[RTW89_REGD_NUM];
};

struct rtwb_sar_indicator {		/* rtw89_sar_indicator_from_acpi */
	int		enable_sync;
	u_int		fields;
	uint8_t		(*rfpath_to_antidx)(uint8_t);
	uint8_t		tblsel[NUM_OF_RTW89_ACPI_SAR_RF_PATH];
};

struct rtwb_sar_cfg_acpi {
	uint8_t		downgrade_2tx;
	u_int		valid_num;
	struct rtwb_sar_table tables[MAX_NUM_OF_RTW89_ACPI_SAR_TBL];
	struct rtwb_sar_indicator indicator;
};

struct rtwb_sar_parm {			/* struct rtw89_sar_parm */
	uint32_t	center_freq;
	uint8_t		ntx;
	int		force_path;
	int		path;
};

/*
 * Hardware keys (rtwb_cam.c). One slot per key net80211 can hold for the
 * BSS: the pairwise key, then group keys 0-3. Each says which key
 * net80211 wants installed (copied when it asks, generation `gen') and
 * what the security CAM holds (`hw_gen'); the key task makes the second
 * follow the first. A key is used by the hardware only while both agree.
 */
#define RTWB_SEC_CAM_NUM	128	/* chip->scam_num */
#define RTWB_SEC_CAM_LEN	20	/* RTW89_SEC_CAM_LEN */
/* pairwise key, group keys 0-3, IGTKs 4-5: slot 1 + k_id for the last */
#define RTWB_NKEYS		(1 + IEEE80211_GROUP_NKID)

struct rtwb_key {
	/* wanted: set by rtwb_set_key/rtwb_delete_key at IPL_NET */
	struct ieee80211_key *k;	/* NULL: none */
	u_int		gen;
	uint8_t		type;		/* RTW89_SEC_KEY_TYPE_* */
	uint8_t		keyidx;		/* k_id */
	uint8_t		key[16];
	/* installed: set by the key task */
	int		hw_valid;
	u_int		hw_gen;
	uint8_t		sec_cam_idx;	/* rtw89_sec_cam_entry.sec_cam_idx */
	uint8_t		addr_cam_slot;	/* index in the address CAM entry */
};

struct aml_node;

#define RTWB_TRACK_WORK_PERIOD	2	/* seconds, RTW89_TRACK_WORK_PERIOD */
#define RTWB_TRACK_PS_WORK_PERIOD 100	/* ms, RTW89_TRACK_PS_WORK_PERIOD */

struct rtwb_softc {
	struct device		sc_dev;
	struct ieee80211com	sc_ic;
	int			(*sc_newstate)(struct ieee80211com *,
				    enum ieee80211_state, int);
	struct rwlock		sc_ioctl_rwl;

	pci_chipset_tag_t	sc_pc;
	pcitag_t		sc_tag;
	bus_dma_tag_t		sc_dmat;
	bus_space_tag_t		sc_st;
	bus_space_handle_t	sc_sh;
	bus_size_t		sc_sz;
	void			*sc_ih;

	int			sc_flags;
#define RTWB_F_POWERON		0x0001
#define RTWB_F_PROBE_DONE	0x0002
#define RTWB_F_FW_RDY		0x0004	/* firmware running */
#define RTWB_F_RUNNING		0x0008	/* core started (RTW89_FLAG_RUNNING) */
#define RTWB_F_ATTACHED		0x0010	/* network interface attached */
#define RTWB_F_SUSPENDED	0x0020	/* between DVACT_QUIESCE and _WAKEUP */
#define RTWB_F_PCI_SUSPENDED	0x0040	/* rtwb_pci_suspend ran, no resume yet */

	/* Interrupt masks and state (struct rtw89_pci). */
	uint32_t		sc_halt_c2h_intrs;
	uint32_t		sc_intrs[2];
	int			sc_intr_running;	/* rtwpci->running */

	/* C2H events handled on sc_taskq (rtwdev->c2h_work). */
	struct mbuf_queue	sc_c2h_queue;
	struct task		sc_c2h_task;

	/*
	 * Work that takes sc_ioctl_rwl runs on its own task queue, so that
	 * waiting for the lock never stalls systq.
	 */
	struct taskq		*sc_taskq;
	struct timeout		sc_track_to;
	struct task		sc_track_task;	/* rtwdev->track_work */
	struct timeout		sc_track_ps_to;
	struct task		sc_track_ps_task; /* rtwdev->track_ps_work */
	struct task		sc_regd_task;	/* cfg80211 regulatory hints */
	struct task		sc_newstate_task; /* net80211 state changes */
	enum ieee80211_state	sc_ns_nstate;	/* for sc_newstate_task */
	int			sc_ns_arg;
	struct task		sc_conf_tx_task; /* EDCA and slot time changes */
	struct task		sc_ba_task;	/* Block Ack session changes */
	struct task		sc_chan_task;	/* the AP's width changed */
	struct task		sc_key_task;	/* hardware key changes */
	int			sc_deauth_sent;	/* rtwb_leave_deauth */
	struct rtwb_key		sc_keys[RTWB_NKEYS];
	uint32_t		sc_sec_cam_map[RTWB_SEC_CAM_NUM / 32];
	uint16_t		sc_ba_start_tidmask;	/* RX */
	uint16_t		sc_ba_stop_tidmask;
	uint16_t		sc_txba_start_tidmask;
	uint16_t		sc_txba_stop_tidmask;
	uint16_t		sc_ba_ssn[IEEE80211_NUM_TID];
	uint16_t		sc_ba_winsize[IEEE80211_NUM_TID];
	char			sc_regd_hint[3];	/* country for regd_task */
	int			sc_bss_country_done;	/* country IE looked at */
	int			sc_have_beacon;	/* BSS beacon since assoc */
	int			sc_he_off;	/* HEON cleared for a non-HE BSS */
	void			(*sc_recv_mgmt)(struct ieee80211com *,
				    struct mbuf *, struct ieee80211_node *,
				    struct ieee80211_rxinfo *, int);

	struct rtwb_stats	sc_stats;
	struct rtwb_traffic_stats sc_tfc;
	struct rtwb_traffic_stats sc_tfc_ps;	/* rtwvif->stats_ps, 100 ms */

	/* Power save (rtwb_ps.c) */
	uint8_t			sc_ps_mode;	/* RTW89_PS_MODE_* */
	int			sc_lps_enabled;	/* rtwdev->lps_enabled */
	int			sc_lps_on;	/* RTW89_FLAG_LEISURE_PS */
	int			sc_low_power;	/* RTW89_FLAG_LOW_POWER_MODE */
	uint8_t			sc_rpwm_seq_num;
	uint8_t			sc_cpwm_seq_num;
	struct mutex		sc_rpwm_mtx;	/* rtwdev->rpwm_lock */

	uint8_t			sc_cv;		/* chip cut version */
	uint8_t			sc_acv;		/* analog cut version */

	struct rtwb_efuse	sc_efuse;
	struct rtwb_fw_secure	sc_fw_sec;
	struct rtwb_fw		sc_fw;
	uint8_t			sc_h2c_seq;
	struct rtwb_wait_info	sc_fw_ofld_wait;
	uint8_t			sc_pkt_offload[howmany(RTW89_MAX_PKT_OFLD_NUM,
				    NBBY)];
	struct rtwb_hw_scan_info sc_scan;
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
	uint32_t		sc_qfullmsk;	/* TX rings without room */
	struct rtwb_rx_ring	sc_rx[RTWB_RXCH_NUM];

	/* PHY (rtwb_phy.c) */
	struct rtwb_bb_gain_info sc_bb_gain;
	struct rtwb_vif		sc_vif;
	struct rtwb_sta		sc_sta;		/* the AP, in station mode */
	int			sc_pure_mon_vif; /* pure_monitor_mode_vif */
	uint32_t		sc_rx_fltr;	/* rtw89_hal::rx_fltr */
	int			sc_conf_monitor; /* IEEE80211_CONF_MONITOR */
	struct rtwb_chan	sc_chan;
	struct rtwb_chan_rcd	sc_chan_rcd;
	int			sc_entity_active;	/* PHY_0 entity state */
	struct rtwb_txpwr_info	*sc_txpwr;	/* rtwb_txpwr.c */
	struct aml_node		*sc_acpi_node;	/* ACPI_HANDLE(rtwdev->dev) */
	struct rtwb_sar_cfg_acpi *sc_sar;	/* NULL: RTW89_SAR_SOURCE_NONE */
	struct rtwb_rx_info	*sc_rxinfo;	/* rtwb_rx.c */

	/* Efuse-derived PHY calibration (rtwb_efuse.c) */
	struct rtwb_phy_efuse_gain sc_efuse_gain;
	struct rtwb_power_trim_info sc_pwr_trim;

	/* Dynamic mechanisms (rtwb_dm.c) */
	struct rtwb_phy_stat	sc_phystat;
	struct rtwb_phy_ch_info	sc_ch_info;
	struct rtwb_env_monitor_info sc_env_monitor;
	struct rtwb_dig_info	sc_dig;
	struct rtwb_edcca_bak	sc_edcca_bak;
	/* RTW89_FLAG_BFEE_MON, RTW89_FLAG_BFEE_EN, BFEE_TIMER_KEEP */
	int			sc_bfee_mon;
	int			sc_bfee_en;
	int			sc_bfee_timer_keep;
	struct rtwb_cfo_tracking_info sc_cfo;
	struct timeout		sc_cfo_to;
	struct task		sc_cfo_task;	/* rtwdev->cfo_track_work */
	struct rtwb_phy_ul_tb_info sc_ul_tb;

	/* RF calibration (rtwb_rfk.c) */
	struct rtwb_rfk		sc_rfk;

	/* Wi-Fi/BT coexistence (rtwb_coex.c) */
	struct rtwb_btc		sc_btc;
};

#define DEVNAME(sc)	((sc)->sc_dev.dv_xname)

/* rtw89 core.h, RTW89_RSSI_RAW_TO_DBM */
#define RTWB_RSSI_RAW_TO_DBM(rssi)	((int8_t)((rssi) >> RSSI_FACTOR) - MAX_RSSI)

#ifdef RTWB_DEBUG
#define DPRINTF(x)	do { printf x; } while (0)
#else
#define DPRINTF(x)	do { } while (0)
#endif

/* Bitfield helpers, as in Linux <linux/bitfield.h>; mask must be constant. */
#define FIELD_GET(_m, _v)	(((_v) & (_m)) >> (__builtin_ctz(_m)))
#define FIELD_PREP(_m, _v)	(((_v) << (__builtin_ctz(_m))) & (_m))
#define FIELD_PREP_CONST(_m, _v)	FIELD_PREP(_m, _v)

/* rtw89 core.h */
#define RTW89_FW_VER_CODE(major, minor, sub, idx)	\
	(((major) << 24) | ((minor) << 16) | ((sub) << 8) | (idx))

/*
 * MMIO accessors, mirroring rtw89_{read,write}{8,16,32}[_set,_clr,_mask].
 * As in rtw89_pci_ops_read{8,16,32}, reads in the CMAC range are aligned
 * 32-bit reads (rtwb_pci_read32_cmac).
 */
#define RTWB_ACCESS_CMAC(reg)	\
	((reg) >= R_AX_CMAC_REG_START && (reg) <= R_AX_CMAC_REG_END)

uint32_t rtwb_pci_read32_cmac(struct rtwb_softc *, uint32_t);

static inline uint32_t
rtwb_read32(struct rtwb_softc *sc, uint32_t reg)
{
	if (RTWB_ACCESS_CMAC(reg))
		return rtwb_pci_read32_cmac(sc, reg);
	return bus_space_read_4(sc->sc_st, sc->sc_sh, reg);
}

static inline uint16_t
rtwb_read16(struct rtwb_softc *sc, uint32_t reg)
{
	if (RTWB_ACCESS_CMAC(reg))
		return rtwb_pci_read32_cmac(sc, reg & ~0x3) >>
		    ((reg & 0x3) * 8);
	return bus_space_read_2(sc->sc_st, sc->sc_sh, reg);
}

static inline uint8_t
rtwb_read8(struct rtwb_softc *sc, uint32_t reg)
{
	if (RTWB_ACCESS_CMAC(reg))
		return rtwb_pci_read32_cmac(sc, reg & ~0x3) >>
		    ((reg & 0x3) * 8);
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
int	rtwb_mac_check_cmac_en(struct rtwb_softc *);
int	rtwb_mac_txpwr_write32(struct rtwb_softc *, uint32_t, uint32_t);
int	rtwb_mac_stop_sch_tx(struct rtwb_softc *, uint32_t *);
int	rtwb_mac_resume_sch_tx(struct rtwb_softc *, uint32_t);
int	rtwb_mac_txpwr_write32_mask(struct rtwb_softc *, uint32_t, uint32_t,
	    uint32_t);
int	rtwb_mac_cfg_ppdu_status(struct rtwb_softc *, int);
void	rtwb_mac_update_rts_threshold(struct rtwb_softc *);
void	rtwb_mac_flush_txq(struct rtwb_softc *);
int	rtwb_mac_add_vif(struct rtwb_softc *);
int	rtwb_mac_remove_vif(struct rtwb_softc *);
void	rtwb_mac_set_rx_fltr(struct rtwb_softc *, uint32_t);
void	rtwb_mac_configure_filter(struct rtwb_softc *);
void	rtwb_mac_port_cfg_rx_sync(struct rtwb_softc *, int);
void	rtwb_mac_port_update(struct rtwb_softc *);
void	rtwb_mac_vif_type_mapping(struct rtwb_softc *, int);
void	rtwb_mac_bf_assoc(struct rtwb_softc *);
void	rtwb_mac_bf_disassoc(struct rtwb_softc *);
void	rtwb_mac_bf_monitor_calc(struct rtwb_softc *, int);
void	rtwb_mac_bf_monitor_track(struct rtwb_softc *);

/* rtwb_pci.c */
int	rtwb_pci_alloc(struct rtwb_softc *);
int	rtwb_pci_mac_pre_init(struct rtwb_softc *);
void	rtwb_pci_mac_pre_deinit(struct rtwb_softc *);
int	rtwb_pci_mac_post_init(struct rtwb_softc *);
void	rtwb_pci_suspend(struct rtwb_softc *);
void	rtwb_pci_resume(struct rtwb_softc *);
int	rtwb_pci_h2c_tx(struct rtwb_softc *, const void *, size_t, int);
void	rtwb_pci_config_intr_mask(struct rtwb_softc *);
int	rtwb_pci_intr(void *);
void	rtwb_pci_start(struct rtwb_softc *);
void	rtwb_pci_stop(struct rtwb_softc *);
void	rtwb_pci_flush_queues(struct rtwb_softc *);
void	rtwb_pci_deinit(struct rtwb_softc *);
void	rtwb_pci_reset(struct rtwb_softc *);
void	rtwb_pci_recalc_int_mit(struct rtwb_softc *);
int	rtwb_pci_tx_write(struct rtwb_softc *, struct mbuf *,
	    struct ieee80211_node *, const struct rtwb_tx_desc_info *);
void	rtwb_pci_tx_kick_off(struct rtwb_softc *, int);
int	rtwb_pci_check_and_reclaim_tx_resource(struct rtwb_softc *, int);

/* rtwb_tx.c */
int	rtwb_core_get_ch_dma(struct rtwb_softc *, uint8_t);
uint16_t rtwb_rate_bitmap(struct ieee80211com *, struct ieee80211_node *,
	    int);
void	rtwb_core_fill_txdesc(const struct rtwb_tx_desc_info *, void *);
void	rtwb_start(struct ifnet *);
void	rtwb_tx_resume(struct rtwb_softc *);

/* if_rtwb.c */
uint8_t	rtwb_he_phy_cap0(int);
void	rtwb_query_rxdesc(struct rtwb_rx_desc_info *, const uint8_t *,
	    uint32_t);
void	rtwb_rx(struct rtwb_softc *, struct rtwb_rx_desc_info *,
	    struct mbuf *);
void	rtwb_rx_attach(struct rtwb_softc *);
void	rtwb_rx_input(struct rtwb_softc *);
void	rtwb_rx_reset(struct rtwb_softc *);

/* rtwb_cam.c */
int	rtwb_set_key(struct ieee80211com *, struct ieee80211_node *,
	    struct ieee80211_key *);
void	rtwb_delete_key(struct ieee80211com *, struct ieee80211_node *,
	    struct ieee80211_key *);
void	rtwb_key_task(void *);
void	rtwb_cam_reset_keys(struct rtwb_softc *, int, int);
const struct rtwb_key *rtwb_cam_hw_key(struct rtwb_softc *,
	    const struct ieee80211_key *);

/* rtwb_fw.c */
int	rtwb_fw_load(struct rtwb_softc *);
int	rtwb_fw_download(struct rtwb_softc *);
int	rtwb_fw_setup_phycap(struct rtwb_softc *);
int	rtwb_fw_recognize_elements(struct rtwb_softc *);
void	rtwb_fw_dump_msg(struct rtwb_softc *, const char *, const uint8_t *,
	    size_t);
int	rtwb_fw_h2c_send(struct rtwb_softc *, uint8_t, uint8_t, uint8_t, int,
	    int, const void *, size_t);
int	rtwb_fw_h2c_set_ofld_cfg(struct rtwb_softc *);
int	rtwb_fw_msg_reg(struct rtwb_softc *, uint8_t, int, uint32_t *,
	    uint8_t *, uint32_t *);
int	rtwb_fw_h2c_rf_reg(struct rtwb_softc *, const struct rtwb_rf_reg_info *,
	    uint16_t, uint8_t);
int	rtwb_fw_h2c_fw_log(struct rtwb_softc *);
int	rtwb_fw_h2c_macid_pause(struct rtwb_softc *, uint8_t, uint8_t, int);
int	rtwb_fw_h2c_role_maintain(struct rtwb_softc *, uint8_t);
int	rtwb_fw_h2c_join_info(struct rtwb_softc *, int);
int	rtwb_fw_h2c_cam(struct rtwb_softc *);
int	rtwb_fw_h2c_sec_key(struct rtwb_softc *, const struct rtwb_key *);
int	rtwb_fw_h2c_default_cmac_tbl(struct rtwb_softc *);
int	rtwb_fw_h2c_rf_ntfy_mcc(struct rtwb_softc *);
int	rtwb_fw_h2c_add_pkt_offload(struct rtwb_softc *, uint8_t *,
	    const uint8_t *, size_t);
int	rtwb_fw_h2c_del_pkt_offload(struct rtwb_softc *, uint8_t);
int	rtwb_fw_h2c_scan_list_offload(struct rtwb_softc *,
	    const struct rtwb_mac_chinfo *, int);
int	rtwb_fw_h2c_scan_offload(struct rtwb_softc *, int);
int	rtwb_fw_h2c_assoc_cmac_tbl(struct rtwb_softc *);
int	rtwb_fw_h2c_ra(struct rtwb_softc *, const struct rtwb_ra_info *, int);
int	rtwb_fw_h2c_set_bcn_fltr_cfg(struct rtwb_softc *, int);
int	rtwb_fw_h2c_tp_offload(struct rtwb_softc *);
int	rtwb_fw_h2c_lps_parm(struct rtwb_softc *, uint8_t, uint8_t, uint8_t);
int	rtwb_fw_h2c_rssi_offload(struct rtwb_softc *, uint8_t, uint8_t);
int	rtwb_fw_h2c_set_edca(struct rtwb_softc *, uint8_t, uint32_t);
int	rtwb_fw_h2c_ba_cam(struct rtwb_softc *, int, uint8_t, uint16_t,
	    uint16_t);
int	rtwb_fw_h2c_general_pkt(struct rtwb_softc *, struct ieee80211_node *);
void	rtwb_fw_release_general_pkt_list(struct rtwb_softc *);
void	rtwb_fw_pkt_drop_sta(struct rtwb_softc *);
void	rtwb_fw_complete_cond(struct rtwb_softc *, u_int, int);
void	rtwb_fw_c2h_irqsafe(struct rtwb_softc *, struct mbuf *);
void	rtwb_fw_c2h_work(void *);
void	rtwb_fw_c2h_purge_obsoleted_scan_events(struct rtwb_softc *);

/* rtwb_scan.c */
int	rtwb_scan_hw_scan(struct rtwb_softc *);
void	rtwb_scan_cancel_hw_scan(struct rtwb_softc *);
void	rtwb_scan_c2h_scanofld_rsp_atomic(struct rtwb_softc *, struct mbuf *,
	    uint32_t);
void	rtwb_scan_c2h_scanofld_rsp(struct rtwb_softc *, const uint8_t *,
	    uint32_t);

/* rtwb_phy.c */
uint32_t rtwb_phy_read_rf_v1(struct rtwb_softc *, int, uint32_t, uint32_t);
int	rtwb_phy_write_rf_v1(struct rtwb_softc *, int, uint32_t, uint32_t,
	    uint32_t);
int	rtwb_phy_init_bb_reg(struct rtwb_softc *);
int	rtwb_phy_init_rf_reg(struct rtwb_softc *);
int	rtwb_phy_init_rf_nctl(struct rtwb_softc *);
void	rtwb_phy_cfg_txpwr_ul_tb_offset(struct rtwb_softc *);
void	rtwb_phy_set_bss_color(struct rtwb_softc *);
int	rtwb_sta_has_beamformer_cap(const struct rtwb_sta *);
void	rtwb_phy_ra_assoc(struct rtwb_softc *);
void	rtwb_phy_ra_update(struct rtwb_softc *);
void	rtwb_phy_ra_bw_changed(struct rtwb_softc *);

/* rtwb_ps.c */
void	rtwb_ps_update_mode(struct rtwb_softc *);
void	rtwb_mac_notify_wake(struct rtwb_softc *);
void	rtwb_leave_ps_mode(struct rtwb_softc *);
void	rtwb_leave_lps(struct rtwb_softc *);
void	rtwb_recalc_lps(struct rtwb_softc *);
void	rtwb_enter_lps_track(struct rtwb_softc *);
void	rtwb_track_ps_timeout(void *);
void	rtwb_track_ps_task(void *);
void	rtwb_phy_ra_recalc_agg_limit(struct rtwb_softc *);
void	rtwb_phy_c2h_ra_rpt(struct rtwb_softc *, const uint8_t *, uint32_t);

/* rtwb_dm.c */
void	rtwb_phy_dm_init(struct rtwb_softc *);
void	rtwb_phy_ctrl_btg_bt_rx(struct rtwb_softc *, int);
void	rtwb_phy_set_gain_offset(struct rtwb_softc *, uint8_t);
void	rtwb_dm_physts_parsing_init(struct rtwb_softc *);
void	rtwb_dm_env_monitor_init(struct rtwb_softc *);
void	rtwb_dm_bb_ctrl_rx_path(struct rtwb_softc *, uint8_t);
void	rtwb_dm_set_txpwr_ref(struct rtwb_softc *, int16_t);
void	rtwb_dm_dig_suspend(struct rtwb_softc *);
void	rtwb_dm_dig_resume(struct rtwb_softc *, int);
void	rtwb_dm_stat_track(struct rtwb_softc *);
void	rtwb_dm_env_monitor_track(struct rtwb_softc *);
void	rtwb_dm_dig(struct rtwb_softc *);
void	rtwb_rfk_dpk_track(struct rtwb_softc *);
void	rtwb_dm_cfo_parse(struct rtwb_softc *, int16_t, uint8_t);
void	rtwb_dm_cfo_track(struct rtwb_softc *);
void	rtwb_dm_edcca_track(struct rtwb_softc *);
void	rtwb_dm_ul_tb_assoc(struct rtwb_softc *);
void	rtwb_dm_ul_tb_ctrl_track(struct rtwb_softc *);
void	rtwb_dm_cfo_timeout(void *);
void	rtwb_dm_cfo_track_task(void *);
void	rtwb_dm_config_edcca(struct rtwb_softc *, int);

/* rtwb_coex.c */
void	rtwb_coex_init(struct rtwb_softc *);
void	rtwb_coex_ntfy_init(struct rtwb_softc *, uint8_t);
void	rtwb_coex_ntfy_wl_rfk(struct rtwb_softc *, uint8_t, uint8_t, uint8_t);
void	rtwb_coex_ntfy_radio_state(struct rtwb_softc *, int);
void	rtwb_coex_ntfy_poweroff(struct rtwb_softc *);
void	rtwb_coex_ntfy_switch_band(struct rtwb_softc *, uint8_t);
void	rtwb_coex_ntfy_role_info(struct rtwb_softc *, uint8_t);
void	rtwb_coex_ntfy_conn_rfk(struct rtwb_softc *, int);
void	rtwb_coex_ntfy_wl_sta(struct rtwb_softc *);
void	rtwb_coex_ntfy_preserve_bt_time(struct rtwb_softc *, uint32_t);
void	rtwb_coex_bt_devinfo_timeout(void *);
void	rtwb_coex_bt_devinfo_task(void *);
void	rtwb_coex_ntfy_scan_start(struct rtwb_softc *, uint8_t);
void	rtwb_coex_ntfy_scan_finish(struct rtwb_softc *);
void	rtwb_coex_ntfy_specific_packet(struct rtwb_softc *, int);
void	rtwb_coex_ntfy_tx_packet(struct rtwb_softc *, int);
void	rtwb_coex_stop(struct rtwb_softc *);
void	rtwb_coex_c2h_handle(struct rtwb_softc *, const uint8_t *, uint32_t,
	    uint8_t, uint8_t);
uint8_t	rtwb_coex_phymap(struct rtwb_softc *, int, uint8_t);

/* rtwb_rfk.c */
void	rtwb_rfk_init(struct rtwb_softc *);
void	rtwb_rfk_channel(struct rtwb_softc *);
void	rtwb_rfk_band_changed(struct rtwb_softc *);
void	rtwb_rfk_scan(struct rtwb_softc *, int);

/* rtwb_chan.c */
void	rtwb_chan_create(struct rtwb_chan *, uint8_t, uint8_t, uint8_t,
	    uint8_t);
void	rtwb_chan_assign_entity_chan(struct rtwb_softc *,
	    const struct rtwb_chan *);
void	rtwb_set_channel(struct rtwb_softc *, const struct rtwb_chan *);
void	rtwb_set_default_channel(struct rtwb_softc *);

/* rtwb_txpwr.c */
int	rtwb_txpwr_init(struct rtwb_softc *);
void	rtwb_txpwr_free(struct rtwb_softc *);
void	rtwb_txpwr_set(struct rtwb_softc *, const struct rtwb_chan *);
void	rtwb_core_set_chip_txpwr(struct rtwb_softc *);

/* rtwb_regd.c */
void	rtwb_regd_init(struct rtwb_softc *);
uint8_t	rtwb_regd_get(struct rtwb_softc *, uint8_t);
const char *rtwb_regd_get_string(uint8_t);
void	rtwb_regd_setup_channels(struct rtwb_softc *);
void	rtwb_regd_hint_country_ie(struct rtwb_softc *, const uint8_t *);
void	rtwb_regd_hint_disconnect(struct rtwb_softc *);
void	rtwb_regd_task(void *);

/* rtwb_sar.c */
void	rtwb_sar_init(struct rtwb_softc *);
int8_t	rtwb_sar_query(struct rtwb_softc *, const struct rtwb_sar_parm *);
int	rtwb_sar_track(struct rtwb_softc *);
void	rtwb_traffic_stats_accu(struct rtwb_softc *, struct mbuf *, int);
int	rtwb_traffic_stats_calc(struct rtwb_softc *, struct rtwb_traffic_stats *,
	    int);

/* rtwb_efuse.c */
int	rtwb_efuse_read_fw_secure(struct rtwb_softc *);
int	rtwb_efuse_parse(struct rtwb_softc *);


#endif /* _IF_RTWBVAR_H_ */
