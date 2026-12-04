/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wl_cfg.h - fronteira entre a casca do wl (wl_linux.c, que conhece o
 * nucleo e os headers Broadcom) e a camada cfg80211 (wl_cfg80211.c, que
 * so conhece o Linux).  Nenhum header Broadcom aqui.
 */
#ifndef _WL_CFG_H_
#define _WL_CFG_H_

#include <linux/types.h>

struct wl_info;
struct wl_if;
struct net_device;
struct wireless_dev;
struct device;
struct wl_cfg;

/* ---- numeros do wlioctl_defs.h / bcmevent.h (wl 7.14.164.18) ---- */
#define WLC_UP				2
#define WLC_SCAN			50
#define WLC_SCAN_RESULTS		51
#define WLC_DISASSOC			52
#define WLC_SET_AUTH			22
#define WLC_SET_PM			86
#define WLC_GET_BSS_INFO		136
#define WLC_DOWN			3
#define WLC_SET_INFRA			20
#define WLC_SET_SSID			26
#define WLC_SET_KEY			45
#define WLC_SET_CLOSED			68
#define WLC_SET_BCNPRD			76
#define WLC_SET_DTIMPRD			78
#define WLC_SET_AP			118
#define WLC_SET_EAP_RESTRICT		120
#define WLC_SCB_AUTHORIZE		121
#define WLC_SCB_DEAUTHORIZE		122
#define WLC_SET_WSEC			134
#define WLC_GET_BANDLIST		140
#define WLC_GET_ASSOCLIST		159
#define WLC_SET_WPA_AUTH		165
#define WLC_SCB_DEAUTHENTICATE_FOR_REASON 201
#define WLC_GET_VAR			262
#define WLC_SET_VAR			263

#define WLC_BAND_5G			1
#define WLC_BAND_2G			2

#define WPA_AUTH_DISABLED		0x0000
#define WPA_AUTH_UNSPECIFIED		0x0002
#define WPA_AUTH_PSK			0x0004
#define WPA2_AUTH_UNSPECIFIED		0x0040
#define WPA2_AUTH_PSK			0x0080

#define WEP_ENABLED			0x0001
#define TKIP_ENABLED			0x0002
#define AES_ENABLED			0x0004

#define CRYPTO_ALGO_OFF			0
#define CRYPTO_ALGO_WEP1		1
#define CRYPTO_ALGO_TKIP		2
#define CRYPTO_ALGO_WEP128		3
#define CRYPTO_ALGO_AES_CCM		4
#define WL_PRIMARY_KEY			(1 << 1)

#define WL_CHANSPEC_BAND_2G		0x0000
#define WL_CHANSPEC_BAND_5G		0xc000
#define WL_CHANSPEC_BW_20		0x1000
#define WL_CHANSPEC_BW_40		0x1800
#define WL_CHANSPEC_BW_80		0x2000
#define WL_CHANSPEC_CTL_SB_SHIFT	8

#define WL_STA_AUTHE			0x00000008
#define WL_STA_ASSOC			0x00000010
#define WL_STA_AUTHO			0x00000020

#define WLC_E_DEAUTH			5
#define WLC_E_DEAUTH_IND		6
#define WLC_E_ASSOC_IND			8
#define WLC_E_REASSOC_IND		10
#define WLC_E_DISASSOC			11
#define WLC_E_DISASSOC_IND		12
#define WLC_E_MIC_ERROR			17
#define WLC_E_SCAN_COMPLETE		26
#define WLC_E_SET_SSID			0
#define WLC_E_LINK			16
#define WL_EVENTING_MASK_LEN		16

/* wl_wsec_key_t (wlioctl.h), 164 bytes no ARM32 */
struct wl_cfg_wsec_key {
	u32	index;
	u32	len;
	u8	data[32];
	u32	pad_1[18];
	u32	algo;
	u32	flags;
	u32	pad_2[2];
	s32	pad_3;
	s32	iv_initialized;
	s32	pad_4;
	struct {
		u32	hi;
		u16	lo;
	} rxiv;
	u32	pad_5[2];
	u8	ea[6];
};

/* scb_val_t */
struct wl_cfg_scb_val {
	u32	val;
	u8	ea[6];
};

/* wlc_ssid_t */
struct wl_cfg_ssid {
	u32	len;
	u8	ssid[32];
};

/* evento do nucleo ja decodificado pela casca */
struct wl_cfg_event {
	u32		type;
	u32		status;
	u32		reason;
	u32		flags;
	const u8	*addr;		/* 6 bytes */
	const void	*data;
	u32		datalen;
	u8		bsscfgidx;
};

/* ---- casca -> nucleo (wl_linux.c) ---- */
/* erros ja convertidos para -errno; dormem (perimeter) */
int wl_cfg_ioctl(struct wl_if *wlif, int cmd, void *buf, int len);
int wl_cfg_ioctl_int(struct wl_if *wlif, int cmd, int val);
int wl_cfg_iovar(struct wl_if *wlif, const char *name, void *buf, int len,
	bool set);
int wl_cfg_iovar_int(struct wl_if *wlif, const char *name, int val);
/* "bsscfg:<name>" no indice dado, pela interface primaria */
int wl_cfg_bssiovar(struct wl_info *wl, const char *name, int bssidx,
	void *buf, int len, bool set);

struct wl_if *wl_cfg_primary(struct wl_info *wl);
struct net_device *wl_cfg_ifdev(struct wl_if *wlif);
int wl_cfg_ifidx(struct wl_if *wlif);		/* indice do bsscfg */
const u8 *wl_cfg_hwaddr(struct wl_info *wl);
struct device *wl_cfg_device(struct wl_info *wl);

/*
 * BSS extra: cria (ou reaproveita) o bsscfg <bssidx> e devolve a wl_if
 * com uma net_device nova, ainda nao registrada, com o nome pedido.
 */
struct wl_if *wl_cfg_vif_create(struct wl_info *wl, int bssidx,
	const char *name, const u8 *mac);
/* desfaz o que o vif_create deixou (netdev ja desregistrada) */
void wl_cfg_vif_release(struct wl_if *wlif);
/* a primaria recebe uma net_device nova com o nome pedido (modo cfg80211) */
struct wl_if *wl_cfg_primary_prepare(struct wl_info *wl, const char *name);
void wl_cfg_netdev_registered(struct wl_if *wlif, bool registered);

/* ---- camada cfg80211 (wl_cfg80211.c) ---- */
int wl_cfg_attach(struct wl_info *wl, struct wl_cfg **cfgp);
void wl_cfg_detach(struct wl_cfg *cfg);
/* chamado com WL_LOCK (contexto atomico) */
void wl_cfg_event(struct wl_cfg *cfg, struct wl_if *wlif,
	const struct wl_cfg_event *ev);

/* executa fn(arg) com o perimetro e a trava do nucleo (contexto de processo) */
int wl_cfg_locked(struct wl_info *wl, int (*fn)(void *arg), void *arg);
/* bsscfg do nucleo desta interface (ponteiro opaco; chamar com a trava) */
void *wl_cfg_bsscfg(struct wl_if *wlif);
void wl_cfg_netdev_stop(struct wl_cfg *cfg, struct net_device *dev);
void wl_cfg_swap_dev(struct wl_if *a, struct wl_if *b);
void wl_cfg_sta_rx_auth(const u8 *h, unsigned int len);
int wl_cfg_set_mac(struct wl_cfg *cfg, struct wl_if *wlif, const u8 *mac);

/* ---- SAE/WPA3 (wl_wpa3.c) ---- */
/* RSN IE (+ RSNXE) do hostapd no beacon/probe resp (len 0 = do nucleo) */
void wl_wpa3_set_rsn(void *bsscfg, const u8 *ies, size_t len);
void wl_wpa3_forget(void *bsscfg);
void wl_wpa3_set_ptk(const u8 *ea, const u8 *tk, size_t len);
void wl_wpa3_set_mfp(const u8 *ea, bool mfp);
void wl_wpa3_del_sta(const u8 *ea);
void wl_wpa3_set_igtk(const u8 *bss, u16 idx, const u8 *key, size_t len,
	const u8 *seq, size_t seq_len);
void wl_wpa3_del_igtk(const u8 *bss);
int wl_wpa3_send_deauth(void *bsscfg, const u8 *da, u16 reason, bool disassoc);
/* frame 802.11 completo -> ar; com a trava do nucleo */
int wl_wpa3_mgmt_tx(void *bsscfg, const u8 *buf, size_t len);
int wl_wpa3_mgmt_tx_sta(void *bsscfg, const u8 *buf, size_t len);
/* frame de gerencia recebido para o hostapd (wl_cfg80211.c; atomico) */
void wl_cfg_rx_mgmt(void *bsscfg, const u8 *buf, size_t len);

extern bool wl_cfg80211_mode;

#endif /* _WL_CFG_H_ */
