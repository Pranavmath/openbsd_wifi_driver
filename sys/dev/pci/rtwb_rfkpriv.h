/*	$OpenBSD$	*/
/*
 * Interfaces shared by the RF calibration files: rtwb_rfk.c (rtw89
 * rtw8852b_rfk.c: common helpers, DACK, RX DCK, RCK) and its IQK, DPK and
 * TSSI parts in rtwb_rfk_iqk.c, rtwb_rfk_dpk.c and rtwb_rfk_tssi.c.
 */

#define RF_PATH_NUM_8852B	2

/* RFK register tables (struct rtw89_reg5_def), parsed by rtwb_rfk_parse. */
struct rtwb_reg5_def {
	uint8_t		flag;		/* RTW89_RFK_F_* */
	uint8_t		path;
	uint32_t	addr;
	uint32_t	mask;
	uint32_t	data;
};

#define RFK_WRF(_path, _addr, _mask, _data)	\
	{ RTW89_RFK_F_WRF, _path, _addr, _mask, _data }
#define RFK_WM(_addr, _mask, _data)		\
	{ RTW89_RFK_F_WM, 0, _addr, _mask, _data }
#define RFK_WS(_addr, _mask)			\
	{ RTW89_RFK_F_WS, 0, _addr, _mask, 0 }
#define RFK_WC(_addr, _mask)			\
	{ RTW89_RFK_F_WC, 0, _addr, _mask, 0 }
#define RFK_DELAY(_data)			\
	{ RTW89_RFK_F_DELAY, 0, 0, 0, _data }

#define rtwb_rfk_parser(sc, tbl)	\
	rtwb_rfk_parse((sc), (tbl), nitems(tbl))
/* rtw89_rfk_parser_by_cond */
#define rtwb_rfk_parser_by_cond(sc, cond, tbl_t, tbl_f)	do {	\
	if (cond)						\
		rtwb_rfk_parser((sc), (tbl_t));			\
	else							\
		rtwb_rfk_parser((sc), (tbl_f));			\
} while (0)

/* rtw8852b_backup_bb_regs / rtw8852b_backup_rf_regs */
#define BACKUP_BB_REGS_NR	3
#define BACKUP_RF_REGS_NR	11

void	rtwb_rfk_parse(struct rtwb_softc *, const struct rtwb_reg5_def *,
	    size_t);
void	rtwb_rfk_rf_direct_cntrl(struct rtwb_softc *, int, int);
void	rtwb_rfk_drf_direct_cntrl(struct rtwb_softc *, int, int);
void	rtwb_rfk_set_rx_dck(struct rtwb_softc *, int);
uint8_t	rtwb_rfk_kpath(struct rtwb_softc *);
void	rtwb_rfk_wait_rx_mode(struct rtwb_softc *, uint8_t);
void	rtwb_rfk_tmac_tx_pause(struct rtwb_softc *, int);
void	rtwb_rfk_backup_bb_reg(struct rtwb_softc *, uint32_t *);
void	rtwb_rfk_backup_rf_reg(struct rtwb_softc *, uint32_t *, int);
void	rtwb_rfk_restore_bb_reg(struct rtwb_softc *, const uint32_t *);
void	rtwb_rfk_restore_rf_reg(struct rtwb_softc *, const uint32_t *, int);

/* rtw8852b_iqk, rtw8852b_dpk, rtw8852b_tssi, rtw8852b_tssi_scan */
void	rtwb_rfk_iqk(struct rtwb_softc *);
void	rtwb_rfk_dpk(struct rtwb_softc *);
void	rtwb_rfk_tssi(struct rtwb_softc *);
void	rtwb_rfk_tssi_scan(struct rtwb_softc *);
