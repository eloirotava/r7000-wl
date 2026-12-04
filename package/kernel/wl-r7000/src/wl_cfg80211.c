// SPDX-License-Identifier: GPL-2.0
/*
 * wl_cfg80211.c - interface cfg80211/nl80211 para o wl 7.14 (R7000).
 *
 * Faz o radio aparecer no OpenWrt como um phy FullMAC comum (igual ao
 * brcmfmac): hostapd (driver nl80211, AP SME no dispositivo), iw, netifd
 * e LuCI sem nada especifico do wl.  O nucleo continua dono do MLME
 * (beacon, auth/assoc); o hostapd faz o 4-way/802.1X pelos EAPOL que o
 * nucleo entrega na netdev e devolve as chaves por add_key.
 *
 * Fala com o nucleo so por wl_cfg.h (ioctls/iovars), sem headers Broadcom.
 */

#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/ieee80211.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>
#include <linux/unaligned.h>

#include "wl_cfg.h"

#define WL_CFG_MAX_BSS		8

struct wl_vif {
	struct wireless_dev	wdev;
	struct wl_cfg		*cfg;
	struct wl_if		*wlif;
	int			bssidx;
	bool			ap_up;
	struct wl_cfg_ssid	ssid;
	void			*bsscfg;	/* do nucleo (opaco), com o AP no ar */
};

struct wl_cfg {
	struct wiphy		*wiphy;
	struct wl_info		*wl;
	struct wl_vif		*vif[WL_CFG_MAX_BSS];
	u32			chanspec;	/* chanspec em uso (0 = nenhum) */
	bool			radio_cfg;	/* ap/infra/pktc ja aplicados */
	bool			mbss;
	char			country[4];
	bool			country_pending;
	struct ieee80211_supported_band band2g;
	struct ieee80211_supported_band band5g;
	struct mac_address	addrs[WL_CFG_MAX_BSS];
	u32			freq;		/* canal de controle em uso (MHz) */
	u64			cookie;
	struct cfg80211_scan_request *scan_req;
	struct delayed_work	scan_work;
	u8			bw_mask;	/* bw_cap do AP: 1/3/7 */
	/* modo cliente (so o BSS primario, sem APs) */
	bool			sta;
	bool			sta_connected;
	u8			sta_bssid[ETH_ALEN];
	struct delayed_work	sta_work;	/* delayed: cancel_*_sync nao-GPL */
	bool			sta_mfp;	/* PMF com o AP (WPA3) */
	/* SAE como cliente: external auth (o wpa_supplicant faz o SAE) */
	bool			sae;
	u8			sae_join[52];	/* WLC_SET_SSID guardado */
	struct cfg80211_ssid	sae_ssid;
	u32			sae_freq;
	u16			sae_seq;	/* dedup do rx de Auth */
	u8			sae_rsn[2 * (2 + 255)];	/* RSN + RSNXE do supplicant */
	u16			sae_rsn_len;
	u8			sae_scalar[2][32];	/* Commit: nosso, do AP */
	u8			sae_have;		/* bits 0/1 */
	/* IEs que foram no Assoc Request (vao no evento de conexao) */
	u8			sta_req_ie[2 * (2 + 255) + 2 + 16];
	u16			sta_req_ie_len;
	struct delayed_work	sae_work;
};

/* radios registrados, para achar o vif pelo bsscfg nos ganchos do nucleo */
#define WL_CFG_MAX_RADIOS	4
static struct wl_cfg *wl_cfgs[WL_CFG_MAX_RADIOS];

static int ccrev = -1;
module_param(ccrev, int, 0644);
MODULE_PARM_DESC(ccrev, "revisao do codigo de pais no CLM do wl (-1 = tabela da casca, BR=2)");

/* ---------------- canais e capacidades ---------------- */

#define CHAN2G(_c, _f) { .band = NL80211_BAND_2GHZ, .center_freq = (_f), \
	.hw_value = (_c), .max_power = 30 }
#define CHAN5G(_c) { .band = NL80211_BAND_5GHZ, \
	.center_freq = 5000 + 5 * (_c), .hw_value = (_c), .max_power = 30 }

static const struct ieee80211_channel wl_chan2g[] = {
	CHAN2G(1, 2412), CHAN2G(2, 2417), CHAN2G(3, 2422), CHAN2G(4, 2427),
	CHAN2G(5, 2432), CHAN2G(6, 2437), CHAN2G(7, 2442), CHAN2G(8, 2447),
	CHAN2G(9, 2452), CHAN2G(10, 2457), CHAN2G(11, 2462), CHAN2G(12, 2467),
	CHAN2G(13, 2472),
};

static const struct ieee80211_channel wl_chan5g[] = {
	CHAN5G(36), CHAN5G(40), CHAN5G(44), CHAN5G(48),
	CHAN5G(52), CHAN5G(56), CHAN5G(60), CHAN5G(64),
	CHAN5G(100), CHAN5G(104), CHAN5G(108), CHAN5G(112),
	CHAN5G(116), CHAN5G(120), CHAN5G(124), CHAN5G(128),
	CHAN5G(132), CHAN5G(136), CHAN5G(140), CHAN5G(144),
	CHAN5G(149), CHAN5G(153), CHAN5G(157), CHAN5G(161), CHAN5G(165),
};

/* taxas em unidades de 100 kbit/s; hw_value = taxa em 500 kbit/s */
#define RATE(_r, _f) { .bitrate = (_r), .hw_value = (_r) / 5, .flags = (_f) }
static const struct ieee80211_rate wl_rates[] = {
	RATE(10, 0), RATE(20, IEEE80211_RATE_SHORT_PREAMBLE),
	RATE(55, IEEE80211_RATE_SHORT_PREAMBLE),
	RATE(110, IEEE80211_RATE_SHORT_PREAMBLE),
	RATE(60, 0), RATE(90, 0), RATE(120, 0), RATE(180, 0),
	RATE(240, 0), RATE(360, 0), RATE(480, 0), RATE(540, 0),
};
#define WL_RATES_A	(wl_rates + 4)
#define WL_N_RATES_A	8

static const u32 wl_cipher_suites[] = {
	WLAN_CIPHER_SUITE_WEP40,
	WLAN_CIPHER_SUITE_WEP104,
	WLAN_CIPHER_SUITE_TKIP,
	WLAN_CIPHER_SUITE_CCMP,
	/* IGTK do PMF: BIP feito na casca (wl_wpa3.c) */
	WLAN_CIPHER_SUITE_AES_CMAC,
};

/* hostapd faz o SAE: recebe os Auth (e Action) e transmite por mgmt_tx */
static const struct ieee80211_txrx_stypes wl_mgmt_stypes[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_AP] = {
		.tx = 0xffff,
		/* o hostapd se inscreve nestes; so Auth SAE e entregue hoje */
		.rx = BIT(IEEE80211_STYPE_ASSOC_REQ >> 4) |
			BIT(IEEE80211_STYPE_REASSOC_REQ >> 4) |
			BIT(IEEE80211_STYPE_PROBE_REQ >> 4) |
			BIT(IEEE80211_STYPE_DISASSOC >> 4) |
			BIT(IEEE80211_STYPE_AUTH >> 4) |
			BIT(IEEE80211_STYPE_DEAUTH >> 4) |
			BIT(IEEE80211_STYPE_ACTION >> 4),
	},
	[NL80211_IFTYPE_STATION] = {
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) |
			BIT(IEEE80211_STYPE_PROBE_REQ >> 4) |
			BIT(IEEE80211_STYPE_AUTH >> 4),
	},
};

static const struct ieee80211_iface_limit wl_if_limits[] = {
	{ .max = WL_CFG_MAX_BSS, .types = BIT(NL80211_IFTYPE_AP) },
	{ .max = 1, .types = BIT(NL80211_IFTYPE_STATION) },
};

static const struct ieee80211_iface_combination wl_if_comb[] = {
	{
		/* cliente no primario + APs nos secundarios, num so canal (apsta) */
		.limits = wl_if_limits,
		.n_limits = ARRAY_SIZE(wl_if_limits),
		.max_interfaces = WL_CFG_MAX_BSS,
		.num_different_channels = 1,
		.beacon_int_infra_match = true,
	},
};

/* BCM4360: 3x3, HT40, VHT80 */
static void wl_cfg_set_caps(struct ieee80211_supported_band *b, bool vht)
{
	struct ieee80211_sta_ht_cap *ht = &b->ht_cap;

	ht->ht_supported = true;
	ht->cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 | IEEE80211_HT_CAP_SGI_20 |
		IEEE80211_HT_CAP_SGI_40 | IEEE80211_HT_CAP_DSSSCCK40 |
		IEEE80211_HT_CAP_LDPC_CODING | IEEE80211_HT_CAP_TX_STBC |
		(1 << IEEE80211_HT_CAP_RX_STBC_SHIFT) |
		IEEE80211_HT_CAP_MAX_AMSDU;
	ht->ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K;
	ht->ampdu_density = IEEE80211_HT_MPDU_DENSITY_8;
	ht->mcs.rx_mask[0] = 0xff;
	ht->mcs.rx_mask[1] = 0xff;
	ht->mcs.rx_mask[2] = 0xff;
	ht->mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;

	if (vht) {
		struct ieee80211_sta_vht_cap *v = &b->vht_cap;
		u16 map = 0;
		int i;

		for (i = 0; i < 8; i++)
			map |= (i < 3 ? IEEE80211_VHT_MCS_SUPPORT_0_9 :
				IEEE80211_VHT_MCS_NOT_SUPPORTED) << (2 * i);
		v->vht_supported = true;
		v->cap = IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_11454 |
			IEEE80211_VHT_CAP_SHORT_GI_80 |
			IEEE80211_VHT_CAP_RXLDPC | IEEE80211_VHT_CAP_TXSTBC |
			IEEE80211_VHT_CAP_RXSTBC_1 |
			IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE |
			(7 << IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_SHIFT);
		v->vht_mcs.rx_mcs_map = cpu_to_le16(map);
		v->vht_mcs.tx_mcs_map = cpu_to_le16(map);
	}
}

static int wl_cfg_bands(struct wl_cfg *cfg)
{
	struct wiphy *wiphy = cfg->wiphy;
	u32 list[4] = { 0 };
	struct ieee80211_channel *ch;
	int err, i, n2 = 0, n5 = 0;

	err = wl_cfg_ioctl(wl_cfg_primary(cfg->wl), WLC_GET_BANDLIST, list,
		sizeof(list));
	if (err)
		return err;
	for (i = 1; i <= list[0] && i < ARRAY_SIZE(list); i++) {
		if (list[i] == WLC_BAND_2G)
			n2 = 1;
		else if (list[i] == WLC_BAND_5G)
			n5 = 1;
	}

	if (n2) {
		ch = kmemdup(wl_chan2g, sizeof(wl_chan2g), GFP_KERNEL);
		if (!ch)
			return -ENOMEM;
		cfg->band2g.band = NL80211_BAND_2GHZ;
		cfg->band2g.channels = ch;
		cfg->band2g.n_channels = ARRAY_SIZE(wl_chan2g);
		/* o wiphy_register escreve nos flags das taxas: copia gravavel */
		cfg->band2g.bitrates = kmemdup(wl_rates, sizeof(wl_rates),
			GFP_KERNEL);
		if (!cfg->band2g.bitrates)
			return -ENOMEM;
		cfg->band2g.n_bitrates = ARRAY_SIZE(wl_rates);
		wl_cfg_set_caps(&cfg->band2g, false);
		wiphy->bands[NL80211_BAND_2GHZ] = &cfg->band2g;
	}
	if (n5) {
		ch = kmemdup(wl_chan5g, sizeof(wl_chan5g), GFP_KERNEL);
		if (!ch)
			return -ENOMEM;
		cfg->band5g.band = NL80211_BAND_5GHZ;
		cfg->band5g.channels = ch;
		cfg->band5g.n_channels = ARRAY_SIZE(wl_chan5g);
		cfg->band5g.bitrates = kmemdup(WL_RATES_A,
			WL_N_RATES_A * sizeof(*wl_rates), GFP_KERNEL);
		if (!cfg->band5g.bitrates)
			return -ENOMEM;
		cfg->band5g.n_bitrates = WL_N_RATES_A;
		wl_cfg_set_caps(&cfg->band5g, true);
		wiphy->bands[NL80211_BAND_5GHZ] = &cfg->band5g;
	}
	return (n2 || n5) ? 0 : -ENODEV;
}

/* ---------------- utilitarios ---------------- */

static inline struct wl_vif *wdev_to_vif(struct wireless_dev *wdev)
{
	return container_of(wdev, struct wl_vif, wdev);
}

static struct wl_vif *ndev_to_vif(struct net_device *dev)
{
	return dev->ieee80211_ptr ? wdev_to_vif(dev->ieee80211_ptr) : NULL;
}

static bool wl_cfg_any_ap_up(struct wl_cfg *cfg)
{
	int i;

	for (i = 0; i < WL_CFG_MAX_BSS; i++)
		if (cfg->vif[i] && cfg->vif[i]->ap_up)
			return true;
	return false;
}

/* chandef -> chanspec do wl (d11ac) */
static u32 wl_cfg_chanspec(const struct cfg80211_chan_def *c)
{
	u32 ch = c->chan->hw_value, band, cs, sb = 0, center;

	band = c->chan->band == NL80211_BAND_2GHZ ? WL_CHANSPEC_BAND_2G :
		WL_CHANSPEC_BAND_5G;
	switch (c->width) {
	case NL80211_CHAN_WIDTH_40:
		center = ieee80211_frequency_to_channel(c->center_freq1);
		sb = ch > center ? 1 : 0;	/* LU : LL */
		cs = center | WL_CHANSPEC_BW_40;
		break;
	case NL80211_CHAN_WIDTH_80:
		center = ieee80211_frequency_to_channel(c->center_freq1);
		/* sub-banda de controle: LL, LU, UL, UU (de 4 em 4 canais) */
		sb = (ch + 6 - center) / 4;
		cs = center | WL_CHANSPEC_BW_80;
		break;
	default:
		cs = ch | WL_CHANSPEC_BW_20;
		break;
	}
	return cs | band | (sb << WL_CHANSPEC_CTL_SB_SHIFT);
}

/* liga/desliga um BSS no nucleo ("bss" leva {indice, valor} no dado) */
static int wl_cfg_bss_updown(struct wl_cfg *cfg, int bssidx, bool up)
{
	s32 v[2] = { bssidx, up };

	return wl_cfg_iovar(wl_cfg_primary(cfg->wl), "bss", v, sizeof(v), true);
}

/*
 * Revisao do CLM por pais quando o ccrev nao e dado.  A revisao padrao
 * (0) de alguns paises nao traz os canais/larguras que a tabela
 * regulatoria do kernel permite: BR/0 recusa 80 MHz no 5 GHz; BR/2 e a
 * que a configuracao de fabrica do R7000 usa.
 */
static const struct {
	char	cc[3];
	s8	rev;
} wl_cfg_ccrevs[] = {
	{ "BR", 2 },
};

static s32 wl_cfg_ccrev(const char *cc)
{
	int i;

	if (ccrev >= 0)
		return ccrev;
	for (i = 0; i < ARRAY_SIZE(wl_cfg_ccrevs); i++)
		if (!memcmp(wl_cfg_ccrevs[i].cc, cc, 2))
			return wl_cfg_ccrevs[i].rev;
	return -1;
}

static int wl_cfg_apply_country(struct wl_cfg *cfg)
{
	struct {
		char	abbrev[4];
		s32	rev;
		char	ccode[4];
	} c = { .rev = wl_cfg_ccrev(cfg->country) };

	if (!cfg->country_pending)
		return 0;
	memcpy(c.abbrev, cfg->country, 3);
	memcpy(c.ccode, cfg->country, 3);
	cfg->country_pending = false;
	return wl_cfg_iovar(wl_cfg_primary(cfg->wl), "country", &c, sizeof(c),
		true);
}

/*
 * Config do radio que o nucleo so aceita em down (o mesmo que o
 * broadcom.sh fazia): AP, infra, pktc 0 (com packet chaining o
 * wlc_rxframe_chainable le NULL no 1o trafego WPA e da panic), mbss.
 */
static int wl_cfg_radio_cfg(struct wl_cfg *cfg)
{
	struct wl_if *p = wl_cfg_primary(cfg->wl);

	if (cfg->sta_connected && cfg->vif[0]) {
		/* o down derruba a associacao: o supplicant reconecta */
		cfg->sta_connected = false;
		cfg80211_disconnected(wl_cfg_ifdev(cfg->vif[0]->wlif),
			WLAN_REASON_UNSPECIFIED, NULL, 0, true, GFP_KERNEL);
	}
	wl_cfg_ioctl_int(p, WLC_DOWN, 0);
	wl_cfg_ioctl_int(p, WLC_SET_AP, !cfg->sta);
	wl_cfg_iovar_int(p, "apsta", cfg->sta);
	/* roaming e do supplicant (como no brcmfmac): o do nucleo trocava de
	 * BSSID e de canal por conta propria, levando junto os APs do apsta */
	wl_cfg_iovar_int(p, "roam_off", 1);
	wl_cfg_ioctl_int(p, WLC_SET_INFRA, 1);
	wl_cfg_iovar_int(p, "pktc", 0);
	/*
	 * Cliente sem associacao: com MPC o nucleo desliga o radio, e o Auth
	 * do SAE (mgmt_tx, antes do join) com o chip desligado travava o
	 * barramento e o SoC inteiro (sem oops; o watchdog reiniciava).
	 */
	wl_cfg_iovar_int(p, "mpc", cfg->sta ? 0 : 1);
	wl_cfg_iovar_int(p, "mbss", cfg->mbss);
	{
		/*
		 * {banda (1=5G, 2=2G), mascara 20/40/80}.  O 2.4 vem 0x1: HT40
		 * do hostapd seria recusado.  Mas o bw_cap maior que a largura
		 * em uso estraga o enlace (cliente HT20 cai para 1 Mbit/s):
		 * segue a largura que o hostapd escolheu.
		 */
		s32 bw[2] = { 2, cfg->bw_mask ? cfg->bw_mask & 0x3 : 0x1 };

		wl_cfg_iovar(p, "bw_cap", bw, sizeof(bw), true);
		bw[0] = 1;
		bw[1] = cfg->bw_mask ? cfg->bw_mask : 0x7;
		wl_cfg_iovar(p, "bw_cap", bw, sizeof(bw), true);
	}
	wl_cfg_apply_country(cfg);
	cfg->radio_cfg = true;
	return 0;
}

/* religa os BSS que estavam no ar depois de um down do radio */
static void wl_cfg_reup(struct wl_cfg *cfg)
{
	struct wl_if *p = wl_cfg_primary(cfg->wl);
	struct wl_vif *vif;
	int i;

	wl_cfg_ioctl_int(p, WLC_UP, 0);
	for (i = 0; i < WL_CFG_MAX_BSS; i++) {
		vif = cfg->vif[i];
		if (!vif || !vif->ap_up)
			continue;
		if (i == 0)
			wl_cfg_ioctl(vif->wlif, WLC_SET_SSID, &vif->ssid,
				sizeof(vif->ssid));
		else
			wl_cfg_bss_updown(cfg, i, true);
	}
}

/*
 * MAC de um BSS com o radio no ar: o nucleo recusa cur_etheraddr e o
 * hostapd (que poe o BSSID na netdev antes de subir o BSS extra) falhava
 * com "Failed to add BSS".  Radio em down, troca, e os BSS voltam.
 */
int wl_cfg_set_mac(struct wl_cfg *cfg, struct wl_if *wlif, const u8 *mac)
{
	u8 ea[ETH_ALEN];
	int err;

	memcpy(ea, mac, ETH_ALEN);
	wl_cfg_ioctl_int(wl_cfg_primary(cfg->wl), WLC_DOWN, 0);
	err = wl_cfg_iovar(wlif, "cur_etheraddr", ea, ETH_ALEN, true);
	wl_cfg_reup(cfg);
	return err;
}

/* ---------------- interfaces ---------------- */

static struct wl_vif *wl_cfg_vif_alloc(struct wl_cfg *cfg, struct wl_if *wlif,
	int bssidx, enum nl80211_iftype type)
{
	struct wl_vif *vif = kzalloc(sizeof(*vif), GFP_KERNEL);
	struct net_device *dev = wl_cfg_ifdev(wlif);

	if (!vif)
		return NULL;
	vif->cfg = cfg;
	vif->wlif = wlif;
	vif->bssidx = bssidx;
	vif->wdev.wiphy = cfg->wiphy;
	vif->wdev.iftype = type;
	vif->wdev.netdev = dev;
	dev->ieee80211_ptr = &vif->wdev;
	SET_NETDEV_DEV(dev, wiphy_dev(cfg->wiphy));
	cfg->vif[bssidx] = vif;
	return vif;
}

/* MAC do BSS n: o da primaria com o bit local e +n no ultimo byte */
static void wl_cfg_bss_mac(struct wl_cfg *cfg, int n, u8 *mac)
{
	memcpy(mac, wl_cfg_hwaddr(cfg->wl), ETH_ALEN);
	mac[0] |= 0x02;
	mac[5] += n;
}

static void wl_cfg_vif_destructor(struct net_device *dev)
{
	kfree(ndev_to_vif(dev));
}

static struct wireless_dev *wl_cfg_add_sta_swap(struct wl_cfg *cfg,
	const char *name, struct vif_params *params)
{
	struct wl_vif *ap = cfg->vif[0], *sta;
	struct wl_if *wlif, *pwlif = ap->wlif;
	struct net_device *ndev, *pdev = wl_cfg_ifdev(pwlif);
	u8 mac[ETH_ALEN], pmac[ETH_ALEN];
	int idx, err;

	for (idx = 1; idx < WL_CFG_MAX_BSS; idx++)
		if (!cfg->vif[idx])
			break;
	if (idx == WL_CFG_MAX_BSS)
		return ERR_PTR(-ENOSPC);
	if (params && is_valid_ether_addr(params->macaddr))
		memcpy(mac, params->macaddr, ETH_ALEN);
	else
		wl_cfg_bss_mac(cfg, idx, mac);
	memcpy(pmac, pdev->dev_addr, ETH_ALEN);

	cfg->mbss = true;
	wl_cfg_radio_cfg(cfg);		/* down: bsscfg novo e MACs */
	wlif = wl_cfg_vif_create(cfg->wl, idx, name, mac);
	if (IS_ERR_OR_NULL(wlif))
		return ERR_PTR(wlif ? PTR_ERR(wlif) : -EIO);
	sta = wl_cfg_vif_alloc(cfg, wlif, idx, NL80211_IFTYPE_STATION);
	if (!sta) {
		wl_cfg_vif_release(wlif);
		return ERR_PTR(-ENOMEM);
	}
	ndev = wl_cfg_ifdev(wlif);

	/* netdev nova -> bsscfg 0 (cliente); a do AP -> bsscfg idx */
	wl_cfg_swap_dev(pwlif, wlif);
	sta->wlif = pwlif;
	sta->bssidx = 0;
	sta->bsscfg = NULL;
	ap->wlif = wlif;
	ap->bssidx = idx;
	ap->bsscfg = NULL;
	cfg->vif[0] = sta;
	cfg->vif[idx] = ap;
	wl_cfg_iovar(pwlif, "cur_etheraddr", mac, ETH_ALEN, true);
	wl_cfg_iovar(wlif, "cur_etheraddr", pmac, ETH_ALEN, true);
	/* ciclo de vida segue o papel: secundaria sai pelo cfg80211 */
	ndev->needs_free_netdev = false;
	ndev->priv_destructor = NULL;
	pdev->needs_free_netdev = true;
	pdev->priv_destructor = wl_cfg_vif_destructor;

	cfg->sta = true;
	cfg->radio_cfg = false;
	err = cfg80211_register_netdevice(ndev);
	if (err) {
		netdev_err(pdev, "cliente %s nao registrado (%d)\n", name, err);
		return ERR_PTR(err);
	}
	netif_carrier_on(ndev);
	netdev_info(ndev, "cliente no bsscfg 0; AP %s no bsscfg %d\n",
		pdev->name, idx);
	return &sta->wdev;
}

static struct wireless_dev *wl_cfg_add_vif(struct wiphy *wiphy,
	const char *name, unsigned char name_assign_type,
	enum nl80211_iftype type, struct vif_params *params)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_if *wlif;
	struct wl_vif *vif;
	struct net_device *dev;
	bool was_up;
	u8 mac[ETH_ALEN];
	int idx, err;

	/*
	 * Cliente novo com a primaria num AP ainda parado (o hostapd do
	 * OpenWrt cria o AP primeiro e o deixa parado ate o cliente conectar):
	 * o cliente fica com o bsscfg 0 e o AP vai para um secundario.
	 */
	if (type == NL80211_IFTYPE_STATION && !cfg->sta && cfg->vif[0] &&
	    cfg->vif[0]->wdev.iftype == NL80211_IFTYPE_AP &&
	    !cfg->vif[0]->ap_up)
		return wl_cfg_add_sta_swap(cfg, name, params);
	if (type != NL80211_IFTYPE_AP)
		return ERR_PTR(-EOPNOTSUPP);

	for (idx = 1; idx < WL_CFG_MAX_BSS; idx++)
		if (!cfg->vif[idx])
			break;
	if (idx == WL_CFG_MAX_BSS)
		return ERR_PTR(-ENOSPC);

	if (params && is_valid_ether_addr(params->macaddr))
		memcpy(mac, params->macaddr, ETH_ALEN);
	else
		wl_cfg_bss_mac(cfg, idx, mac);

	/* bsscfg novo e cur_etheraddr dele so com o radio em down */
	was_up = wl_cfg_any_ap_up(cfg);
	cfg->mbss = true;
	wl_cfg_radio_cfg(cfg);

	wlif = wl_cfg_vif_create(cfg->wl, idx, name, mac);
	if (IS_ERR_OR_NULL(wlif)) {
		err = wlif ? PTR_ERR(wlif) : -EIO;
		goto out_err;
	}

	vif = wl_cfg_vif_alloc(cfg, wlif, idx, type);
	if (!vif) {
		wl_cfg_vif_release(wlif);
		err = -ENOMEM;
		goto out_err;
	}
	dev = wl_cfg_ifdev(wlif);
	dev->needs_free_netdev = true;
	dev->priv_destructor = wl_cfg_vif_destructor;

	err = cfg80211_register_netdevice(dev);
	if (err) {
		cfg->vif[idx] = NULL;
		dev->ieee80211_ptr = NULL;
		kfree(vif);
		wl_cfg_vif_release(wlif);
		goto out_err;
	}
	wl_cfg_netdev_registered(wlif, true);
	if (was_up)
		wl_cfg_reup(cfg);
	return &vif->wdev;

out_err:
	if (was_up)
		wl_cfg_reup(cfg);
	return ERR_PTR(err);
}

static int wl_cfg_stop_ap(struct wiphy *wiphy, struct net_device *dev,
	unsigned int link_id);

static int wl_cfg_del_vif(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	struct wl_vif *vif = wdev_to_vif(wdev);
	struct wl_cfg *cfg = vif->cfg;
	struct net_device *dev = wdev->netdev;

	/* a primaria e do driver: so muda de tipo/nome (como no brcmfmac) */
	if (vif->bssidx == 0)
		return -EOPNOTSUPP;

	if (vif->ap_up)
		wl_cfg_stop_ap(wiphy, dev, 0);
	cfg->vif[vif->bssidx] = NULL;
	wl_cfg_netdev_registered(vif->wlif, false);
	wl_cfg_vif_release(vif->wlif);
	/* libera netdev e vif (priv_destructor) */
	cfg80211_unregister_netdevice(dev);
	return 0;
}

static int wl_cfg_change_vif(struct wiphy *wiphy, struct net_device *dev,
	enum nl80211_iftype type, struct vif_params *params)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_vif *vif = ndev_to_vif(dev);

	if (!vif || (type != NL80211_IFTYPE_AP && type != NL80211_IFTYPE_STATION))
		return -EOPNOTSUPP;
	if (type == NL80211_IFTYPE_STATION) {
		/*
		 * Cliente so no primario (bsscfg 0, como no apsta do nucleo); os
		 * APs ficam nos secundarios, no canal do cliente.
		 */
		if (vif->bssidx != 0 || vif->ap_up)
			return -EBUSY;
	}
	cfg->sta = type == NL80211_IFTYPE_STATION;
	/*
	 * Carrier sempre ligado (AP parado ou cliente sem enlace): o operstate
	 * do cliente fica com o supplicant (dormant ate conectar).  Sem
	 * carrier a interface aparece "down" e o wifi-scripts
	 * (find_reusable_wdev, para FullMAC) a reaproveita para outro papel:
	 * AP e cliente no mesmo radio trocavam a interface entre si.
	 */
	netif_carrier_on(dev);
	cfg->radio_cfg = false;
	dev->ieee80211_ptr->iftype = type;
	return 0;
}

/* ---------------- AP ---------------- */

static int wl_cfg_security(struct wl_vif *vif, struct cfg80211_crypto_settings *c,
	bool privacy)
{
	u32 wsec = 0, wpa_auth = WPA_AUTH_DISABLED;
	int i;

	for (i = 0; i < c->n_ciphers_pairwise; i++) {
		switch (c->ciphers_pairwise[i]) {
		case WLAN_CIPHER_SUITE_CCMP:
			wsec |= AES_ENABLED;
			break;
		case WLAN_CIPHER_SUITE_TKIP:
			wsec |= TKIP_ENABLED;
			break;
		case WLAN_CIPHER_SUITE_WEP40:
		case WLAN_CIPHER_SUITE_WEP104:
			wsec |= WEP_ENABLED;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}
	if (c->cipher_group == WLAN_CIPHER_SUITE_TKIP)
		wsec |= TKIP_ENABLED;
	if (!wsec && privacy)
		wsec = WEP_ENABLED;

	for (i = 0; i < c->n_akm_suites; i++) {
		bool wpa2 = c->wpa_versions & NL80211_WPA_VERSION_2;
		bool wpa1 = c->wpa_versions & NL80211_WPA_VERSION_1;

		switch (c->akm_suites[i]) {
		case WLAN_AKM_SUITE_PSK:
			if (wpa2)
				wpa_auth |= WPA2_AUTH_PSK;
			if (wpa1)
				wpa_auth |= WPA_AUTH_PSK;
			break;
		case WLAN_AKM_SUITE_8021X:
			if (wpa2)
				wpa_auth |= WPA2_AUTH_UNSPECIFIED;
			if (wpa1)
				wpa_auth |= WPA_AUTH_UNSPECIFIED;
			break;
		case WLAN_AKM_SUITE_SAE:
			/* SAE no hostapd; para o nucleo e um PSK (wl_wpa3.c) */
			wpa_auth |= WPA2_AUTH_PSK;
			break;
		default:
			/* FT, SHA256, OWE...: ainda nao */
			return -EOPNOTSUPP;
		}
	}

	wl_cfg_ioctl_int(vif->wlif, WLC_SET_WSEC, wsec);
	wl_cfg_ioctl_int(vif->wlif, WLC_SET_WPA_AUTH, wpa_auth);
	/* com WPA so passa 802.1X ate o hostapd autorizar a estacao */
	wl_cfg_ioctl_int(vif->wlif, WLC_SET_EAP_RESTRICT,
		wpa_auth != WPA_AUTH_DISABLED);
	return 0;
}

static int wl_cfg_get_bsscfg(void *arg)
{
	struct wl_vif *vif = arg;

	vif->bsscfg = wl_cfg_bsscfg(vif->wlif);
	return vif->bsscfg ? 0 : -ENODEV;
}

/*
 * O nucleo so sabe montar RSN IE de PSK/802.1X sem MFP.  Se o hostapd pede
 * SAE ou MFP, o beacon/probe resp leva o RSN IE dele (wl_wpa3.c).
 */
static void wl_cfg_rsn_override(struct wl_vif *vif, const u8 *tail,
	size_t tail_len)
{
	const u8 *ie = cfg80211_find_ie(WLAN_EID_RSN, tail, tail_len);
	const u8 *rsnx = cfg80211_find_ie(WLAN_EID_RSNX, tail, tail_len);
	u8 buf[2 * (2 + 255)];
	size_t len = 0;
	bool want = false;

	if (!vif->bsscfg)
		return;
	/*
	 * O beacon/probe resp sempre leva o RSN IE (e o RSNXE) do hostapd: e
	 * o que ele compara com o do 4-way (msg 3/4).  O do nucleo diferia
	 * (SAE, MFP, RSNXE; e com WPA2-EAP o cliente saia com IE_DIFFERENT).
	 */
	if (ie && ie[1] >= 2 + 4)
		want = true;
	if (want) {
		memcpy(buf, ie, 2 + ie[1]);
		len = 2 + ie[1];
		if (rsnx) {
			memcpy(buf + len, rsnx, 2 + rsnx[1]);
			len += 2 + rsnx[1];
		}
	}
	wl_wpa3_set_rsn(vif->bsscfg, buf, len);
}

static int wl_cfg_start_ap(struct wiphy *wiphy, struct net_device *dev,
	struct cfg80211_ap_settings *s)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_vif *vif = ndev_to_vif(dev);
	struct wl_if *p = wl_cfg_primary(cfg->wl);
	u32 cs = wl_cfg_chanspec(&s->chandef);
	bool others = wl_cfg_any_ap_up(cfg);
	int err;

	if (!vif)
		return -ENODEV;
	if (s->ssid_len > IEEE80211_MAX_SSID_LEN)
		return -EINVAL;

	/*
	 * radio: primeira BSS no ar ou mudanca de canal.  Com cliente (apsta)
	 * o radio e o canal sao dele: o AP sobe no canal em uso.
	 */
	if (!cfg->sta &&
	    (!others || cs != cfg->chanspec || cfg->country_pending)) {
		switch (s->chandef.width) {
		case NL80211_CHAN_WIDTH_40:
			cfg->bw_mask = 0x3;
			break;
		case NL80211_CHAN_WIDTH_80:
			cfg->bw_mask = 0x7;
			break;
		default:
			cfg->bw_mask = 0x1;
		}
		wl_cfg_radio_cfg(cfg);
		err = wl_cfg_iovar(p, "chanspec", &cs, sizeof(cs), true);
		if (err) {
			netdev_err(dev, "chanspec 0x%04x recusado (%d)\n", cs, err);
			return err;
		}
		cfg->chanspec = cs;
		if (s->beacon_interval)
			wl_cfg_ioctl_int(p, WLC_SET_BCNPRD, s->beacon_interval);
		if (s->dtim_period)
			wl_cfg_ioctl_int(p, WLC_SET_DTIMPRD, s->dtim_period);
		if (others)
			wl_cfg_reup(cfg);
		else
			wl_cfg_ioctl_int(p, WLC_UP, 0);
	}

	err = wl_cfg_security(vif, &s->crypto, s->privacy);
	if (err)
		return err;
	if (s->chandef.chan)
		cfg->freq = s->chandef.chan->center_freq;
	wl_cfg_locked(cfg->wl, wl_cfg_get_bsscfg, vif);
	wl_cfg_rsn_override(vif, s->beacon.tail, s->beacon.tail_len);
	wl_cfg_ioctl_int(vif->wlif, WLC_SET_CLOSED,
		s->hidden_ssid != NL80211_HIDDEN_SSID_NOT_IN_USE);

	memset(&vif->ssid, 0, sizeof(vif->ssid));
	vif->ssid.len = s->ssid_len;
	memcpy(vif->ssid.ssid, s->ssid, s->ssid_len);

	if (vif->bssidx == 0) {
		err = wl_cfg_ioctl(vif->wlif, WLC_SET_SSID, &vif->ssid,
			sizeof(vif->ssid));
	} else {
		err = wl_cfg_bssiovar(cfg->wl, "ssid", vif->bssidx, &vif->ssid,
			sizeof(vif->ssid), true);
		if (!err)
			err = wl_cfg_bss_updown(cfg, vif->bssidx, true);
	}
	if (err) {
		netdev_err(dev, "BSS %d nao subiu (%d)\n", vif->bssidx, err);
		return err;
	}
	vif->ap_up = true;
	netif_carrier_on(dev);
	return 0;
}

static int wl_cfg_change_beacon(struct wiphy *wiphy, struct net_device *dev,
	struct cfg80211_ap_update *info)
{
	/* beacon/probe resp sao montados pelo nucleo; so o RSN IE pode vir
	 * do hostapd (vale no proximo beacon) */
	struct wl_vif *vif = ndev_to_vif(dev);

	if (vif && info->beacon.tail)
		wl_cfg_rsn_override(vif, info->beacon.tail,
			info->beacon.tail_len);
	return 0;
}

static int wl_cfg_stop_ap(struct wiphy *wiphy, struct net_device *dev,
	unsigned int link_id)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_vif *vif = ndev_to_vif(dev);

	if (!vif || !vif->ap_up)
		return 0;
	vif->ap_up = false;
	/* carrier fica (ver wl_cfg_change_vif): AP parado nao e "down" */
	if (vif->bsscfg)
		wl_wpa3_forget(vif->bsscfg);
	wl_wpa3_del_igtk(dev->dev_addr);
	vif->bsscfg = NULL;
	wl_cfg_bss_updown(cfg, vif->bssidx, false);
	if (!wl_cfg_any_ap_up(cfg)) {
		wl_cfg_ioctl_int(wl_cfg_primary(cfg->wl), WLC_DOWN, 0);
		cfg->chanspec = 0;
		cfg->bw_mask = 0;
	}
	return 0;
}

/* ---------------- chaves ---------------- */

static bool wl_cfg_sta_mfp(struct wiphy *wiphy)
{
	return ((struct wl_cfg *)wiphy_priv(wiphy))->sta_mfp;
}

static int wl_cfg_add_key(struct wiphy *wiphy, struct net_device *dev,
	int link_id, u8 key_idx, bool pairwise, const u8 *mac_addr,
	struct key_params *params)
{
	struct wl_vif *vif = ndev_to_vif(dev);
	struct wl_cfg_wsec_key key = { 0 };

	if (!vif || params->key_len > sizeof(key.data))
		return -EINVAL;

	key.index = key_idx;
	key.len = params->key_len;
	memcpy(key.data, params->key, params->key_len);

	switch (params->cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
		key.algo = CRYPTO_ALGO_WEP1;
		break;
	case WLAN_CIPHER_SUITE_WEP104:
		key.algo = CRYPTO_ALGO_WEP128;
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		/* no AP a ordem dos MIC do hostapd ja e a do nucleo */
		key.algo = CRYPTO_ALGO_TKIP;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
		key.algo = CRYPTO_ALGO_AES_CCM;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
		/* IGTK: o BIP e da casca (wl_wpa3.c), o nucleo nao a conhece */
		if (vif->wdev.iftype == NL80211_IFTYPE_AP && !pairwise)
			wl_wpa3_set_igtk(dev->dev_addr, key_idx, params->key,
				params->key_len, params->seq, params->seq_len);
		return 0;
	default:
		return -EOPNOTSUPP;
	}

	if (pairwise && mac_addr) {
		memcpy(key.ea, mac_addr, ETH_ALEN);
		/* PMF em software: a PTK tambem cifra a gerencia (wl_wpa3.c) */
		if (vif->wdev.iftype == NL80211_IFTYPE_AP ||
		    (vif->wdev.iftype == NL80211_IFTYPE_STATION &&
		     wl_cfg_sta_mfp(wiphy)))
			wl_wpa3_set_ptk(mac_addr, params->key,
				params->cipher == WLAN_CIPHER_SUITE_CCMP ?
				params->key_len : 0);
		/* cliente: o nucleo quer os MIC do TKIP na ordem tx/rx dele */
		if (vif->wdev.iftype == NL80211_IFTYPE_STATION &&
		    params->cipher == WLAN_CIPHER_SUITE_TKIP && key.len == 32) {
			u8 t[8];

			memcpy(t, key.data + 16, 8);
			memcpy(key.data + 16, key.data + 24, 8);
			memcpy(key.data + 24, t, 8);
		}
	} else if (vif->wdev.iftype == NL80211_IFTYPE_STATION) {
		/* cliente: grupo so de recepcao */
		key.flags = 0;
	} else {
		/* chave de grupo: a que o AP usa para transmitir */
		key.flags = WL_PRIMARY_KEY;
	}
	return wl_cfg_ioctl(vif->wlif, WLC_SET_KEY, &key, sizeof(key));
}

static int wl_cfg_del_key(struct wiphy *wiphy, struct net_device *dev,
	int link_id, u8 key_idx, bool pairwise, const u8 *mac_addr)
{
	struct wl_vif *vif = ndev_to_vif(dev);
	struct wl_cfg_wsec_key key = { 0 };

	if (!vif)
		return -EINVAL;
	key.index = key_idx;
	key.algo = CRYPTO_ALGO_OFF;
	if (pairwise && mac_addr)
		memcpy(key.ea, mac_addr, ETH_ALEN);
	/* sem a estacao (ja saiu) o nucleo responde erro: tanto faz */
	wl_cfg_ioctl(vif->wlif, WLC_SET_KEY, &key, sizeof(key));
	return 0;
}

static int wl_cfg_set_default_key(struct wiphy *wiphy, struct net_device *dev,
	int link_id, u8 key_idx, bool unicast, bool multicast)
{
	/* a de grupo ja entra como primaria no add_key */
	return 0;
}

/* ---------------- estacoes ---------------- */

static int wl_cfg_change_station(struct wiphy *wiphy, struct net_device *dev,
	const u8 *mac, struct station_parameters *params)
{
	struct wl_vif *vif = ndev_to_vif(dev);
	u8 ea[ETH_ALEN];

	if (!vif)
		return -EINVAL;
	if (params->sta_flags_mask & BIT(NL80211_STA_FLAG_MFP))
		wl_wpa3_set_mfp(mac, params->sta_flags_set &
			BIT(NL80211_STA_FLAG_MFP));
	if (!(params->sta_flags_mask & BIT(NL80211_STA_FLAG_AUTHORIZED)))
		return 0;
	memcpy(ea, mac, ETH_ALEN);
	return wl_cfg_ioctl(vif->wlif,
		(params->sta_flags_set & BIT(NL80211_STA_FLAG_AUTHORIZED)) ?
		WLC_SCB_AUTHORIZE : WLC_SCB_DEAUTHORIZE, ea, ETH_ALEN);
}

static int wl_cfg_del_station(struct wiphy *wiphy, struct net_device *dev,
	struct station_del_parameters *params)
{
	struct wl_vif *vif = ndev_to_vif(dev);
	struct wl_cfg_scb_val scb = { 0 };

	if (!vif || !vif->ap_up)
		return 0;
	if (params->mac)
		memcpy(scb.ea, params->mac, ETH_ALEN);
	else
		eth_broadcast_addr(scb.ea);
	scb.val = params->reason_code ? params->reason_code :
		WLAN_REASON_DEAUTH_LEAVING;
	/* PMF: o deauth do nucleo sai em claro; o protegido vai antes */
	wl_wpa3_send_deauth(vif->bsscfg,
		params->mac && !is_broadcast_ether_addr(params->mac) ?
		params->mac : NULL, scb.val,
		params->subtype == (IEEE80211_STYPE_DISASSOC >> 4));
	wl_cfg_ioctl(vif->wlif, WLC_SCB_DEAUTHENTICATE_FOR_REASON, &scb,
		sizeof(scb));
	return 0;
}

/* sta_info_t versao 5 (wlioctl.h), alinhamento natural do ARM EABI */
struct wl_sta_info {
	u16	ver;
	u16	len;
	u16	cap;
	u32	flags;
	u32	idle;
	u8	ea[6];
	struct {
		u32	count;
		u8	rates[16];
	} rateset;
	u32	in;
	u32	listen_interval_inms;
	u32	tx_pkts;
	u32	tx_failures;
	u32	rx_ucast_pkts;
	u32	rx_mcast_pkts;
	u32	tx_rate;		/* kbit/s */
	u32	rx_rate;
	u32	rx_decrypt_succeeds;
	u32	rx_decrypt_failures;
	u32	tx_tot_pkts;
	u32	rx_tot_pkts;
	u32	tx_mcast_pkts;
	u64	tx_tot_bytes;
	u64	rx_tot_bytes;
	u64	tx_ucast_bytes;
	u64	tx_mcast_bytes;
	u64	rx_ucast_bytes;
	u64	rx_mcast_bytes;
	s8	rssi[4];
	s8	nf[4];
};

static int wl_cfg_get_station(struct wiphy *wiphy, struct net_device *dev,
	const u8 *mac, struct station_info *sinfo)
{
	struct wl_vif *vif = ndev_to_vif(dev);
	struct wl_sta_info *si;
	u8 *buf;
	int err, i, n = 0, sum = 0;

	if (!vif)
		return -EINVAL;
	buf = kzalloc(512, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	memcpy(buf, mac, ETH_ALEN);
	err = wl_cfg_iovar(vif->wlif, "sta_info", buf, 512, false);
	if (err)
		goto out;
	si = (struct wl_sta_info *)buf;
	if (!(si->flags & WL_STA_ASSOC)) {
		err = -ENOENT;
		goto out;
	}

	sinfo->filled |= BIT_ULL(NL80211_STA_INFO_INACTIVE_TIME) |
		BIT_ULL(NL80211_STA_INFO_CONNECTED_TIME) |
		BIT_ULL(NL80211_STA_INFO_STA_FLAGS);
	sinfo->inactive_time = si->idle * 1000;
	sinfo->connected_time = si->in;
	sinfo->sta_flags.mask = BIT(NL80211_STA_FLAG_AUTHORIZED) |
		BIT(NL80211_STA_FLAG_AUTHENTICATED) |
		BIT(NL80211_STA_FLAG_ASSOCIATED);
	if (si->flags & WL_STA_AUTHO)
		sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_AUTHORIZED);
	if (si->flags & WL_STA_AUTHE)
		sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_AUTHENTICATED);
	sinfo->sta_flags.set |= BIT(NL80211_STA_FLAG_ASSOCIATED);

	if (si->len >= offsetof(struct wl_sta_info, rx_rate) + 4) {
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_PACKETS) |
			BIT_ULL(NL80211_STA_INFO_RX_PACKETS) |
			BIT_ULL(NL80211_STA_INFO_TX_FAILED);
		sinfo->tx_packets = si->tx_pkts;
		sinfo->rx_packets = si->rx_ucast_pkts + si->rx_mcast_pkts;
		sinfo->tx_failed = si->tx_failures;
		if (si->tx_rate) {
			sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
			sinfo->txrate.legacy = si->tx_rate / 100;
		}
		if (si->rx_rate) {
			sinfo->filled |= BIT_ULL(NL80211_STA_INFO_RX_BITRATE);
			sinfo->rxrate.legacy = si->rx_rate / 100;
		}
	}
	if (si->len >= sizeof(*si)) {
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_BYTES64) |
			BIT_ULL(NL80211_STA_INFO_RX_BYTES64);
		sinfo->tx_bytes = si->tx_tot_bytes;
		sinfo->rx_bytes = si->rx_tot_bytes;
		for (i = 0; i < 4; i++) {
			if (si->rssi[i] < 0) {
				sum += si->rssi[i];
				n++;
			}
		}
		if (n) {
			sinfo->filled |= BIT_ULL(NL80211_STA_INFO_SIGNAL);
			sinfo->signal = sum / n;
		}
	}
out:
	kfree(buf);
	return err;
}

static int wl_cfg_dump_station(struct wiphy *wiphy, struct net_device *dev,
	int idx, u8 *mac, struct station_info *sinfo)
{
	struct wl_vif *vif = ndev_to_vif(dev);
	u32 *ml;
	int err;

	if (!vif || !vif->ap_up)
		return -ENOENT;
	ml = kzalloc(4 + 128 * ETH_ALEN, GFP_KERNEL);
	if (!ml)
		return -ENOMEM;
	ml[0] = 128;
	err = wl_cfg_ioctl(vif->wlif, WLC_GET_ASSOCLIST, ml, 4 + 128 * ETH_ALEN);
	if (!err && idx >= ml[0])
		err = -ENOENT;
	if (!err) {
		memcpy(mac, (u8 *)(ml + 1) + idx * ETH_ALEN, ETH_ALEN);
		err = wl_cfg_get_station(wiphy, dev, mac, sinfo);
	}
	kfree(ml);
	return err;
}

/* ---------------- regulatorio ---------------- */

static void wl_cfg_reg_notifier(struct wiphy *wiphy,
	struct regulatory_request *req)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);

	if (!req->alpha2[0] || req->alpha2[0] == '0' ||
	    !memcmp(cfg->country, req->alpha2, 2))
		return;
	memcpy(cfg->country, req->alpha2, 2);
	cfg->country[2] = 0;
	/*
	 * O nucleo so troca de pais com o radio em down: vai no proximo
	 * start_ap/scan/connect (radio_cfg).  Aplicar aqui caia no meio da
	 * inicializacao do hostapd no outro radio (no boot o primeiro hostapd
	 * muda o pais e o 5 GHz falhava com "nl80211 driver initialization
	 * failed").
	 */
	cfg->country_pending = true;
}

static int wl_cfg_get_channel(struct wiphy *wiphy, struct wireless_dev *wdev,
	unsigned int link_id, struct cfg80211_chan_def *chandef)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_vif *vif = wdev_to_vif(wdev);

	if (!vif->ap_up || !wdev->links[0].ap.chandef.chan)
		return -ENODATA;
	*chandef = wdev->links[0].ap.chandef;
	return cfg->chanspec ? 0 : -ENODATA;
}

/* IGTK (PMF): aceita como padrao; o nucleo nao assina com BIP */
static int wl_cfg_set_default_mgmt_key(struct wiphy *wiphy,
	struct net_device *dev, int link_id, u8 key_idx)
{
	return 0;
}

/* ---------------- parametros do phy ---------------- */

static int wl_cfg_set_wiphy_params(struct wiphy *wiphy, int radio_idx,
	u32 changed)
{
	/* rts/frag/distance/retry: o nucleo usa os padroes dele */
	return 0;
}

static int wl_cfg_set_tx_power(struct wiphy *wiphy, struct wireless_dev *wdev,
	int radio_idx, enum nl80211_tx_power_setting type, int mbm)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	s32 q;

	if (type == NL80211_TX_POWER_AUTOMATIC)
		q = 127 * 4;		/* limite do CLM do pais */
	else
		q = mbm / 25;		/* mBm -> 1/4 dBm */
	return wl_cfg_iovar(wl_cfg_primary(cfg->wl), "qtxpower", &q,
		sizeof(q), true);
}

static int wl_cfg_get_tx_power(struct wiphy *wiphy, struct wireless_dev *wdev,
	int radio_idx, unsigned int link_id, int *dbm)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	s32 q = 0;
	int err;

	err = wl_cfg_iovar(wl_cfg_primary(cfg->wl), "qtxpower", &q, sizeof(q),
		false);
	if (err)
		return err;
	*dbm = (q & 0x7f) / 4;
	/*
	 * 127 qdBm = sem limite do usuario: a potencia real fica com o CLM do
	 * pais.  Mostra o maximo regulatorio do canal (o que o iw/LuCI espera)
	 */
	if ((q & 0x7f) == 0x7f && wdev && wdev->links[0].ap.chandef.chan &&
	    wdev->links[0].ap.chandef.chan->max_power)
		*dbm = min_t(int, *dbm,
			wdev->links[0].ap.chandef.chan->max_power);
	return 0;
}

/* ---------------- scan (coexistencia 20/40 do hostapd, LuCI) ---------------- */

/* wl_scan_params_t e wl_bss_info_t v109 (offsets do wlioctl.h para ARM) */
#define WL_SCAN_FIXED		64
#define WL_SCAN_RES_FIXED	12
#define BI_LENGTH		4
#define BI_BSSID		8
#define BI_BCNPRD		14
#define BI_CAP			16
#define BI_CHANSPEC		72
#define BI_RSSI			78
#define BI_IE_OFFSET		116
#define BI_IE_LENGTH		120
#define WL_SCAN_BUF		(16 * 1024)
#define WL_SCAN_TIMEOUT		(10 * HZ)

static u16 wl_cfg_chan_to_cs(struct ieee80211_channel *c)
{
	return c->hw_value | WL_CHANSPEC_BW_20 |
		(c->band == NL80211_BAND_2GHZ ? WL_CHANSPEC_BAND_2G :
		 WL_CHANSPEC_BAND_5G);
}

static int wl_cfg_scan(struct wiphy *wiphy, struct cfg80211_scan_request *req)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_if *p = wl_cfg_primary(cfg->wl);
	int n = min_t(int, req->n_channels, 64), len, i, err;
	u8 *sp;

	/*
	 * O cfg80211 so chama .scan sem scan dele pendente: um scan_req que
	 * sobrou aqui ja foi encerrado (e liberado) por ele, p.ex. no down da
	 * interface na troca AP -> cliente.  Nao concluir; so descartar.
	 */
	if (cfg->scan_req) {
		pr_info("wl cfg: scan_req velho descartado\n");
		cancel_delayed_work(&cfg->scan_work);
		cfg->scan_req = NULL;
	}
	len = WL_SCAN_FIXED + n * sizeof(u16);
	sp = kzalloc(len, GFP_KERNEL);
	if (!sp)
		return -ENOMEM;
	if (req->n_ssids && req->ssids[0].ssid_len) {
		*(u32 *)sp = req->ssids[0].ssid_len;
		memcpy(sp + 4, req->ssids[0].ssid, req->ssids[0].ssid_len);
	}
	eth_broadcast_addr(sp + 36);			/* bssid */
	sp[42] = 2;					/* bss_type: qualquer */
	sp[43] = req->n_ssids ? 0 : 1;			/* ativo / passivo */
	for (i = 44; i < 60; i += 4)			/* tempos: padrao */
		*(s32 *)(sp + i) = -1;
	*(u32 *)(sp + 60) = n;				/* canais, 0 ssids */
	for (i = 0; i < n; i++)
		((u16 *)(sp + WL_SCAN_FIXED))[i] =
			wl_cfg_chan_to_cs(req->channels[i]);

	/* antes do start_ap o radio esta em down: sobe em modo AP */
	if (!wl_cfg_any_ap_up(cfg) && !cfg->sta_connected) {
		wl_cfg_radio_cfg(cfg);
		wl_cfg_ioctl_int(p, WLC_UP, 0);
	}
	cfg->scan_req = req;
	err = wl_cfg_ioctl(p, WLC_SCAN, sp, len);
	if (err == -EBUSY) {
		/* scan velho do nucleo (de antes de um down) ainda marcado */
		wl_cfg_iovar_int(p, "scanabort", 0);
		err = wl_cfg_ioctl(p, WLC_SCAN, sp, len);
	}
	if (err)
		pr_info("wl cfg: scan sta %d ap %d err %d\n", cfg->sta,
			wl_cfg_any_ap_up(cfg), err);
	kfree(sp);
	if (err) {
		cfg->scan_req = NULL;
		return err;
	}
	schedule_delayed_work(&cfg->scan_work, WL_SCAN_TIMEOUT);
	return 0;
}

static struct cfg80211_bss *wl_cfg_scan_inform(struct wl_cfg *cfg,
	const u8 *bi, u32 room)
{
	u32 len = get_unaligned_le32(bi + BI_LENGTH), ie_off, ie_len, freq;
	u16 cs = get_unaligned_le16(bi + BI_CHANSPEC);
	struct ieee80211_channel *chan;
	struct cfg80211_bss *bss;
	enum nl80211_band band;

	if (len < 128 || len > room)
		return NULL;
	ie_off = get_unaligned_le16(bi + BI_IE_OFFSET);
	ie_len = get_unaligned_le32(bi + BI_IE_LENGTH);
	if (ie_off + ie_len > len)
		ie_len = 0;
	band = (cs & 0xc000) == WL_CHANSPEC_BAND_2G ? NL80211_BAND_2GHZ :
		NL80211_BAND_5GHZ;
	/* canal de controle: em 20 MHz e o proprio; senao, o do DS/HT IE */
	freq = ieee80211_channel_to_frequency(cs & 0xff, band);
	if (ie_len) {
		const u8 *ds = cfg80211_find_ie(WLAN_EID_DS_PARAMS,
			bi + ie_off, ie_len);
		const u8 *ht = cfg80211_find_ie(WLAN_EID_HT_OPERATION,
			bi + ie_off, ie_len);

		if (ht && ht[1] >= 1)
			freq = ieee80211_channel_to_frequency(ht[2], band);
		else if (ds && ds[1] >= 1)
			freq = ieee80211_channel_to_frequency(ds[2], band);
	}
	chan = ieee80211_get_channel(cfg->wiphy, freq);
	if (!chan)
		return NULL;
	bss = cfg80211_inform_bss(cfg->wiphy, chan, CFG80211_BSS_FTYPE_UNKNOWN,
		bi + BI_BSSID, 0, get_unaligned_le16(bi + BI_CAP),
		get_unaligned_le16(bi + BI_BCNPRD), ie_len ? bi + ie_off : NULL,
		ie_len, (s16)get_unaligned_le16(bi + BI_RSSI) * 100, GFP_KERNEL);
	return bss;
}

/*
 * ndo_stop: o scan da interface tem de ser concluido (aborted) antes do
 * NETDEV_DOWN do cfg80211.  Senao ele libera o pedido no down e o timeout
 * daqui chamava cfg80211_scan_done com o pedido ja liberado; o scan_msg
 * pendente nunca saia e todo scan seguinte dava -EBUSY (cliente que nao
 * reconecta, hostapd parado em HT_SCAN) ate recarregar o modulo.
 */
void wl_cfg_netdev_stop(struct wl_cfg *cfg, struct net_device *dev)
{
	struct cfg80211_scan_info info = { .aborted = true };

	if (!cfg)
		return;
	cancel_delayed_work_sync(&cfg->scan_work);
	if (cfg->scan_req && cfg->scan_req->wdev == dev->ieee80211_ptr) {
		cfg80211_scan_done(cfg->scan_req, &info);
		cfg->scan_req = NULL;
	} else if (cfg->scan_req) {
		/* scan de outra interface: o timeout continua valendo */
		schedule_delayed_work(&cfg->scan_work, WL_SCAN_TIMEOUT);
	}
}

/* diagnostico: "radio indice valor" -> iovar "bss" {indice, valor} */
static int wl_cfg_bss_set(const char *val, const struct kernel_param *kp)
{
	unsigned int r;
	s32 v[2];

	if (sscanf(val, "%u %d %d", &r, &v[0], &v[1]) != 3 ||
	    r >= WL_CFG_MAX_RADIOS || !wl_cfgs[r])
		return -EINVAL;
	pr_info("wl cfg: bss_set radio %u idx %d val %d -> %d\n", r, v[0], v[1],
		wl_cfg_iovar(wl_cfg_primary(wl_cfgs[r]->wl), "bss", v,
		sizeof(v), true));
	return 0;
}
static const struct kernel_param_ops wl_cfg_bss_set_ops = {
	.set = wl_cfg_bss_set,
};
module_param_cb(bss_set, &wl_cfg_bss_set_ops, NULL, 0200);

/* diagnostico: estado do scan por radio (cat .../parameters/cfg_state) */
static int wl_cfg_state_get(char *buf, const struct kernel_param *kp)
{
	int r, n = 0;

	for (r = 0; r < WL_CFG_MAX_RADIOS; r++) {
		struct wl_cfg *cfg = wl_cfgs[r];

		if (!cfg)
			continue;
		n += scnprintf(buf + n, PAGE_SIZE - n,
			"%s sta %d conn %d scan_req %px pend %d\n",
			wiphy_name(cfg->wiphy), cfg->sta, cfg->sta_connected,
			cfg->scan_req, delayed_work_pending(&cfg->scan_work));
	}
	return n;
}
static const struct kernel_param_ops wl_cfg_state_ops = {
	.get = wl_cfg_state_get,
};
module_param_cb(cfg_state, &wl_cfg_state_ops, NULL, 0444);

static void wl_cfg_scan_work(struct work_struct *work)
{
	struct wl_cfg *cfg = container_of(to_delayed_work(work),
		struct wl_cfg, scan_work);
	struct cfg80211_scan_info info = { .aborted = false };
	u8 *buf;
	u32 count, off, i, used;

	if (!cfg->scan_req)
		return;
	buf = kzalloc(WL_SCAN_BUF, GFP_KERNEL);
	if (buf) {
		*(u32 *)buf = WL_SCAN_BUF;
		if (!wl_cfg_ioctl(wl_cfg_primary(cfg->wl), WLC_SCAN_RESULTS, buf,
		    WL_SCAN_BUF)) {
			used = min_t(u32, get_unaligned_le32(buf), WL_SCAN_BUF);
			count = get_unaligned_le32(buf + 8);
			off = WL_SCAN_RES_FIXED;
			for (i = 0; i < count && off + 128 <= used; i++) {
				cfg80211_put_bss(cfg->wiphy,
					wl_cfg_scan_inform(cfg, buf + off,
					used - off));
				off += get_unaligned_le32(buf + off + BI_LENGTH);
			}
		} else {
			info.aborted = true;
		}
		kfree(buf);
	} else {
		info.aborted = true;
	}
	cfg80211_scan_done(cfg->scan_req, &info);
	cfg->scan_req = NULL;
}

/* ---------------- frames de gerencia (SAE) ---------------- */

struct wl_cfg_tx {
	struct wl_vif	*vif;
	const u8	*buf;
	size_t		len;
};

static void wl_cfg_sae_scalar(struct wl_cfg *cfg, int who, const u8 *f,
	size_t len);

static int wl_cfg_mgmt_tx_locked(void *arg)
{
	struct wl_cfg_tx *t = arg;

	if (!t->vif->bsscfg)
		return -ENETDOWN;
	if (!t->vif->ap_up)
		return wl_wpa3_mgmt_tx_sta(t->vif->bsscfg, t->buf, t->len);
	return wl_wpa3_mgmt_tx(t->vif->bsscfg, t->buf, t->len);
}

static int wl_cfg_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
	struct cfg80211_mgmt_tx_params *params, u64 *cookie)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_cfg_tx t = {
		.vif = wdev_to_vif(wdev), .buf = params->buf, .len = params->len,
	};
	int err;

	if (!t.vif || !(t.vif->ap_up || (cfg->sae && t.vif->bsscfg)))
		return -ENETDOWN;
	if (cfg->sae && !t.vif->ap_up)
		wl_cfg_sae_scalar(cfg, 0, params->buf, params->len);
	err = wl_cfg_locked(cfg->wl, wl_cfg_mgmt_tx_locked, &t);
	if (err)
		return err;
	*cookie = ++cfg->cookie;
	/* sem status de tx do nucleo: o hostapd so usa para log no SAE */
	cfg80211_mgmt_tx_status(wdev, *cookie, params->buf, params->len, true,
		GFP_KERNEL);
	return 0;
}

void wl_cfg_rx_mgmt(void *bsscfg, const u8 *buf, size_t len)
{
	int r, i;

	for (r = 0; r < WL_CFG_MAX_RADIOS; r++) {
		struct wl_cfg *cfg = wl_cfgs[r];

		if (!cfg)
			continue;
		for (i = 0; i < WL_CFG_MAX_BSS; i++) {
			struct wl_vif *vif = cfg->vif[i];

			if (vif && vif->ap_up && vif->bsscfg == bsscfg) {
				cfg80211_rx_mgmt(&vif->wdev, cfg->freq, 0, buf,
					len, 0);
				return;
			}
		}
	}
}

/*
 * ---------------- modo cliente ----------------
 * O nucleo associa (MLME); o wpa_supplicant faz o 4-way pelos EAPOL da
 * netdev (sup_wpa 0) e devolve as chaves por add_key, como no AP.
 */

/* wl_join_params_t: ssid(36) + assoc_params {bssid, bssid_cnt, n, lista} */
#define WL_JOIN_LEN	(36 + 12 + 2)

/*
 * ---------------- SAE (WPA3) como cliente ----------------
 * O nucleo nao tem SAE.  external auth do cfg80211 (como o brcmfmac): o
 * wpa_supplicant faz Commit/Confirm com Auth via mgmt_tx e recebe os do AP
 * pelo gancho de rx (wl_cfg_sta_rx_auth).  Concluido, o nucleo associa com
 * o Auth Open dele e o RSN IE do supplicant com o PMKID do SAE: o caminho
 * de cache de PMKSA do padrao, que o AP aceita sem novo SAE.
 */
static int wl_cfg_sae_prep(struct wl_cfg *cfg, struct cfg80211_connect_params *sme,
	struct ieee80211_channel **chan)
{
	const u8 *rsn = cfg80211_find_ie(WLAN_EID_RSN, sme->ie, sme->ie_len);
	const u8 *rsnx = cfg80211_find_ie(WLAN_EID_RSNX, sme->ie, sme->ie_len);
	const u8 *bssid = sme->bssid ? sme->bssid : sme->bssid_hint;
	struct cfg80211_bss *bss;

	if (!rsn)
		return -EINVAL;
	bss = cfg80211_get_bss(cfg->wiphy, sme->channel ? sme->channel :
		sme->channel_hint, bssid, sme->ssid, sme->ssid_len,
		IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY);
	if (!bss)
		return -ENOENT;
	*chan = bss->channel;
	cfg->sae_freq = bss->channel->center_freq;
	memcpy(cfg->sta_bssid, bss->bssid, ETH_ALEN);
	cfg80211_put_bss(cfg->wiphy, bss);

	cfg->sae_ssid.ssid_len = sme->ssid_len;
	memcpy(cfg->sae_ssid.ssid, sme->ssid, sme->ssid_len);
	memcpy(cfg->sae_rsn, rsn, 2 + rsn[1]);
	cfg->sae_rsn_len = 2 + rsn[1];
	if (rsnx) {
		memcpy(cfg->sae_rsn + cfg->sae_rsn_len, rsnx, 2 + rsnx[1]);
		cfg->sae_rsn_len += 2 + rsnx[1];
	}
	return 0;
}

static void wl_cfg_sae_work(struct work_struct *work)
{
	struct wl_cfg *cfg = container_of(to_delayed_work(work), struct wl_cfg,
		sae_work);
	struct cfg80211_external_auth_params ea = {
		.action = NL80211_EXTERNAL_AUTH_START,
		.key_mgmt_suite = WLAN_AKM_SUITE_SAE,
	};
	struct net_device *dev;

	if (!cfg->sae || !cfg->vif[0])
		return;
	dev = wl_cfg_ifdev(cfg->vif[0]->wlif);
	memcpy(ea.bssid, cfg->sta_bssid, ETH_ALEN);
	ea.ssid = cfg->sae_ssid;
	if (cfg80211_external_auth_request(dev, &ea, GFP_KERNEL)) {
		cfg->sae = false;
		cfg80211_connect_result(dev, cfg->sta_bssid, NULL, 0, NULL, 0,
			WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
	}
}

/* escalar do Commit SAE (grupo 19, sem anti-clogging) */
static void wl_cfg_sae_scalar(struct wl_cfg *cfg, int who, const u8 *f,
	size_t len)
{
	const u8 *b = f + 24;
	u16 st;

	if (len < 24 + 8 + 32 || get_unaligned_le16(b) != WLAN_AUTH_SAE ||
	    get_unaligned_le16(b + 2) != 1)
		return;
	st = get_unaligned_le16(b + 4);
	if ((st != 0 && st != 126) || get_unaligned_le16(b + 6) != 19)
		return;
	memcpy(cfg->sae_scalar[who], b + 8, 32);
	cfg->sae_have |= BIT(who);
}

/*
 * PMKID do SAE (802.11-2020 12.4.5.4): L((nosso escalar + escalar do AP)
 * mod r, 0, 128).  O wpa_supplicant nao manda o PMKID no external auth.
 */
static bool wl_cfg_sae_pmkid(struct wl_cfg *cfg, u8 *pmkid)
{
	static const u8 r[32] = {
		0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84,
		0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51,
	};
	u8 sum[32];
	int i, c = 0, ge;

	if (cfg->sae_have != 3)
		return false;
	for (i = 31; i >= 0; i--) {
		c += cfg->sae_scalar[0][i] + cfg->sae_scalar[1][i];
		sum[i] = c;
		c >>= 8;
	}
	ge = c;
	for (i = 0; !ge && i < 32; i++) {
		if (sum[i] != r[i]) {
			ge = sum[i] > r[i];
			break;
		}
		if (i == 31)
			ge = 1;
	}
	if (ge) {
		c = 0;
		for (i = 31; i >= 0; i--) {
			c = sum[i] - r[i] - c;
			sum[i] = c;
			c = c < 0;
		}
	}
	memcpy(pmkid, sum, 16);
	return true;
}

/* RSN IE do supplicant com o PMKID do SAE (antes do group mgmt cipher) */
static size_t wl_cfg_rsn_pmkid(u8 *out, const u8 *ie, const u8 *pmkid)
{
	const u8 *pos = ie + 2 + 2 + 4, *end = ie + 2 + ie[1];
	size_t n;

	pos += 2 + 4 * get_unaligned_le16(pos);		/* pares */
	if (pos + 2 > end)
		return 0;
	pos += 2 + 4 * get_unaligned_le16(pos);		/* AKMs */
	if (pos + 2 > end)
		return 0;
	pos += 2;					/* caps */
	n = pos - ie;
	memcpy(out, ie, n);
	put_unaligned_le16(1, out + n);
	memcpy(out + n + 2, pmkid, 16);
	n += 2 + 16;
	if (pos + 2 <= end)				/* PMKIDs velhos */
		pos += 2 + 16 * get_unaligned_le16(pos);
	if (pos < end) {				/* group mgmt cipher */
		memcpy(out + n, pos, end - pos);
		n += end - pos;
	}
	out[1] = n - 2;
	return n;
}

static int wl_cfg_external_auth(struct wiphy *wiphy, struct net_device *dev,
	struct cfg80211_external_auth_params *params)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_vif *vif = ndev_to_vif(dev);
	u8 buf[2 * (2 + 255) + 2 + 16], pmkid[16];
	const u8 *rsnx;
	size_t n = 0;

	if (!cfg->sae || !vif)
		return -EINVAL;
	netdev_info(dev, "cliente: SAE status %u pmkid %d escalares %u\n",
		params->status, !!params->pmkid, cfg->sae_have);
	if (params->status != WLAN_STATUS_SUCCESS) {
		cfg->sae = false;
		cfg80211_connect_result(dev, cfg->sta_bssid, NULL, 0, NULL, 0,
			params->status, GFP_KERNEL);
		return 0;
	}
	if (params->pmkid)
		n = wl_cfg_rsn_pmkid(buf, cfg->sae_rsn, params->pmkid);
	else if (wl_cfg_sae_pmkid(cfg, pmkid))
		n = wl_cfg_rsn_pmkid(buf, cfg->sae_rsn, pmkid);
	if (!n) {
		n = cfg->sae_rsn[1] + 2;
		memcpy(buf, cfg->sae_rsn, n);
	}
	rsnx = cfg80211_find_ie(WLAN_EID_RSNX, cfg->sae_rsn + 2 +
		cfg->sae_rsn[1], cfg->sae_rsn_len - 2 - cfg->sae_rsn[1]);
	if (rsnx) {
		memcpy(buf + n, rsnx, 2 + rsnx[1]);
		n += 2 + rsnx[1];
	}
	wl_wpa3_set_rsn(vif->bsscfg, buf, n);
	/* o supplicant compara o RSN IE da msg 2/4 com o do Assoc Request */
	memcpy(cfg->sta_req_ie, buf, n);
	cfg->sta_req_ie_len = n;
	cfg->sae = false;
	return wl_cfg_ioctl(vif->wlif, WLC_SET_SSID, cfg->sae_join, WL_JOIN_LEN);
}

/* gancho de rx (wl_pkt.c, atomico): Auth SAE do AP para o supplicant */
void wl_cfg_sta_rx_auth(const u8 *h, unsigned int len)
{
	int r;

	if (len < 24 + 6 || get_unaligned_le16(h + 24) != WLAN_AUTH_SAE)
		return;
	for (r = 0; r < WL_CFG_MAX_RADIOS; r++) {
		struct wl_cfg *cfg = wl_cfgs[r];
		struct wl_vif *vif = cfg ? cfg->vif[0] : NULL;
		struct net_device *dev;

		if (!vif || !cfg->sta || !cfg->sae ||
		    !ether_addr_equal(h + 10, cfg->sta_bssid))
			continue;
		dev = wl_cfg_ifdev(vif->wlif);
		if (!dev || !ether_addr_equal(h + 4, dev->dev_addr) ||
		    get_unaligned_le16(h + 22) == cfg->sae_seq)
			return;
		cfg->sae_seq = get_unaligned_le16(h + 22);
		wl_cfg_sae_scalar(cfg, 1, h, len);
		cfg80211_rx_mgmt(&vif->wdev, cfg->sae_freq, 0, h, len, 0);
		return;
	}
}

static int wl_cfg_connect(struct wiphy *wiphy, struct net_device *dev,
	struct cfg80211_connect_params *sme)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	struct wl_vif *vif = ndev_to_vif(dev);
	struct wl_if *p = wl_cfg_primary(cfg->wl);
	u32 wsec = 0, wpa_auth = WPA_AUTH_DISABLED, akm;
	u8 jp[52] = { 0 };
	struct ieee80211_channel *sae_chan = NULL;
	bool sae = false;
	int i;

	if (!vif || !cfg->sta || sme->ssid_len > IEEE80211_MAX_SSID_LEN)
		return -EOPNOTSUPP;

	for (i = 0; i < sme->crypto.n_ciphers_pairwise; i++) {
		switch (sme->crypto.ciphers_pairwise[i]) {
		case WLAN_CIPHER_SUITE_CCMP:
			wsec |= AES_ENABLED;
			break;
		case WLAN_CIPHER_SUITE_TKIP:
			wsec |= TKIP_ENABLED;
			break;
		case WLAN_CIPHER_SUITE_WEP40:
		case WLAN_CIPHER_SUITE_WEP104:
			wsec |= WEP_ENABLED;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}
	if (sme->crypto.cipher_group == WLAN_CIPHER_SUITE_TKIP)
		wsec |= TKIP_ENABLED;
	if (!wsec && sme->privacy)
		wsec = WEP_ENABLED;
	for (i = 0; i < sme->crypto.n_akm_suites; i++) {
		bool wpa1 = sme->crypto.wpa_versions & NL80211_WPA_VERSION_1;

		akm = sme->crypto.akm_suites[i];
		if (akm == WLAN_AKM_SUITE_PSK)
			wpa_auth |= wpa1 ? WPA_AUTH_PSK : WPA2_AUTH_PSK;
		else if (akm == WLAN_AKM_SUITE_8021X)
			wpa_auth |= wpa1 ? WPA_AUTH_UNSPECIFIED :
				WPA2_AUTH_UNSPECIFIED;
		else if (akm == WLAN_AKM_SUITE_SAE) {
			/* para o nucleo e PSK; o SAE e o 4-way sao do supplicant */
			wpa_auth |= WPA2_AUTH_PSK;
			sae = true;
		} else
			return -EOPNOTSUPP;
	}
	if (sae && wl_cfg_sae_prep(cfg, sme, &sae_chan))
		return -ENOENT;
	if (!vif->bsscfg)
		wl_cfg_locked(cfg->wl, wl_cfg_get_bsscfg, vif);
	cfg->sae = false;
	cfg->sta_req_ie_len = 0;
	cfg->sta_mfp = sme->mfp != NL80211_MFP_NO;

	cfg->sta_connected = false;
	wl_cfg_radio_cfg(cfg);
	if (sae_chan)	/* os Auth do SAE saem no canal do AP */
		wl_cfg_iovar_int(p, "chanspec", wl_cfg_chan_to_cs(sae_chan));
	wl_cfg_ioctl_int(p, WLC_UP, 0);
	wl_cfg_iovar_int(p, "sup_wpa", 0);
	wl_cfg_ioctl_int(p, WLC_SET_PM, dev->ieee80211_ptr->ps ? 2 : 0);
	wl_cfg_ioctl_int(p, WLC_SET_AUTH,
		sme->auth_type == NL80211_AUTHTYPE_SHARED_KEY ? 1 : 0);
	wl_cfg_ioctl_int(p, WLC_SET_WSEC, wsec);
	wl_cfg_ioctl_int(p, WLC_SET_WPA_AUTH, wpa_auth);

	*(u32 *)jp = sme->ssid_len;
	memcpy(jp + 4, sme->ssid, sme->ssid_len);
	if (sme->bssid)
		memcpy(jp + 36, sme->bssid, ETH_ALEN);
	else
		eth_broadcast_addr(jp + 36);
	if (sme->channel) {
		*(s32 *)(jp + 36 + 8) = 1;
		*(u16 *)(jp + 36 + 12) = wl_cfg_chan_to_cs(sme->channel);
	}
	if (sae) {
		/* join so depois do SAE (external_auth), com o PMKID */
		memcpy(cfg->sae_join, jp, sizeof(jp));
		cfg->sae_seq = 0xffff;
		cfg->sae_have = 0;
		cfg->sae = true;
		schedule_delayed_work(&cfg->sae_work, 0);
		return 0;
	}
	wl_wpa3_set_rsn(vif->bsscfg, NULL, 0);
	return wl_cfg_ioctl(p, WLC_SET_SSID, jp, WL_JOIN_LEN);
}

static int wl_cfg_disconnect(struct wiphy *wiphy, struct net_device *dev,
	u16 reason_code)
{
	struct wl_cfg *cfg = wiphy_priv(wiphy);
	bool was = cfg->sta_connected;

	cfg->sta_connected = false;
	wl_cfg_ioctl(wl_cfg_primary(cfg->wl), WLC_DISASSOC, NULL, 0);
	/* carrier fica: o estado do enlace e do supplicant (dormant/up) */
	if (was)
		cfg80211_disconnected(dev, reason_code, NULL, 0, true,
			GFP_KERNEL);
	return 0;
}

/*
 * Power save do cliente (iw ... set power_save; o cfg80211 aplica o padrao
 * na conexao).  Ligado = PM_FAST (2), como o brcmfmac: o PM 1 (classico)
 * que o nucleo usava derrubava a vazao do cliente para poucos Mbit/s.
 */
static int wl_cfg_set_power_mgmt(struct wiphy *wiphy, struct net_device *dev,
	bool enabled, int timeout)
{
	struct wl_vif *vif = ndev_to_vif(dev);

	if (!vif || vif->wdev.iftype != NL80211_IFTYPE_STATION)
		return 0;
	return wl_cfg_ioctl_int(vif->wlif, WLC_SET_PM, enabled ? 2 : 0);
}

/* link no ar: entrega o BSS (bss_info do nucleo) e o resultado */
static void wl_cfg_sta_work(struct work_struct *work)
{
	struct wl_cfg *cfg = container_of(to_delayed_work(work), struct wl_cfg,
		sta_work);
	struct wl_vif *vif = cfg->vif[0];
	struct cfg80211_bss *bss = NULL;
	struct net_device *dev;
	u8 *buf;

	if (!vif || !cfg->sta)
		return;
	dev = wl_cfg_ifdev(vif->wlif);
	buf = kzalloc(2048, GFP_KERNEL);
	if (buf) {
		*(u32 *)buf = 2048;
		if (!wl_cfg_ioctl(vif->wlif, WLC_GET_BSS_INFO, buf, 2048))
			bss = wl_cfg_scan_inform(cfg, buf + 4, 2048 - 4);
		kfree(buf);
	}
	if (!bss) {
		cfg80211_connect_result(dev, cfg->sta_bssid, NULL, 0, NULL, 0,
			WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
		return;
	}
	cfg->sta_connected = true;
	if (cfg->sta_mfp)
		wl_wpa3_set_mfp(cfg->sta_bssid, true);
	netif_carrier_on(dev);
	cfg80211_connect_bss(dev, cfg->sta_bssid, bss,
		cfg->sta_req_ie_len ? cfg->sta_req_ie : NULL,
		cfg->sta_req_ie_len, NULL, 0,
		WLAN_STATUS_SUCCESS, GFP_KERNEL, NL80211_TIMEOUT_UNSPECIFIED);
}

/* eventos do cliente (atomico) */
static void wl_cfg_sta_event(struct wl_cfg *cfg, struct net_device *dev,
	const struct wl_cfg_event *ev)
{
	if (ev->type == WLC_E_SET_SSID || ev->type == WLC_E_LINK)
		netdev_info(dev, "cliente: evento %u status %u reason %u flags 0x%x %pM\n",
			ev->type, ev->status, ev->reason, ev->flags, ev->addr);
	switch (ev->type) {
	case WLC_E_LINK:
		if (ev->flags & 1) {
			memcpy(cfg->sta_bssid, ev->addr, ETH_ALEN);
			schedule_delayed_work(&cfg->sta_work, 0);
			break;
		}
		fallthrough;
	case WLC_E_DEAUTH_IND:
	case WLC_E_DISASSOC_IND:
		if (cfg->sta_connected) {
			cfg->sta_connected = false;
			cfg80211_disconnected(dev, ev->reason, NULL, 0, false,
				GFP_ATOMIC);
		}
		break;
	case WLC_E_SET_SSID:
		if (ev->status && !cfg->sta_connected)
			cfg80211_connect_result(dev, NULL, NULL, 0, NULL, 0,
				WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_ATOMIC);
		break;
	}
}

static const struct cfg80211_ops wl_cfg_ops = {
	.connect		= wl_cfg_connect,
	.external_auth		= wl_cfg_external_auth,
	.disconnect		= wl_cfg_disconnect,
	.add_virtual_intf	= wl_cfg_add_vif,
	.del_virtual_intf	= wl_cfg_del_vif,
	.change_virtual_intf	= wl_cfg_change_vif,
	.start_ap		= wl_cfg_start_ap,
	.change_beacon		= wl_cfg_change_beacon,
	.stop_ap		= wl_cfg_stop_ap,
	.add_key		= wl_cfg_add_key,
	.del_key		= wl_cfg_del_key,
	.set_default_key	= wl_cfg_set_default_key,
	.set_default_mgmt_key	= wl_cfg_set_default_mgmt_key,
	.change_station		= wl_cfg_change_station,
	.del_station		= wl_cfg_del_station,
	.set_power_mgmt		= wl_cfg_set_power_mgmt,
	.get_station		= wl_cfg_get_station,
	.dump_station		= wl_cfg_dump_station,
	.get_channel		= wl_cfg_get_channel,
	.mgmt_tx		= wl_cfg_mgmt_tx,
	.scan			= wl_cfg_scan,
	.set_wiphy_params	= wl_cfg_set_wiphy_params,
	.set_tx_power		= wl_cfg_set_tx_power,
	.get_tx_power		= wl_cfg_get_tx_power,
};

/* ---------------- eventos do nucleo (WL_LOCK, atomico) ---------------- */

void wl_cfg_event(struct wl_cfg *cfg, struct wl_if *wlif,
	const struct wl_cfg_event *ev)
{
	struct net_device *dev;
	struct wl_vif *vif;
	struct station_info *sinfo;

	if (!cfg)
		return;
	if (ev->type == WLC_E_SCAN_COMPLETE) {
		/* mod_delayed_work e GPL-only; o wl.ko nao e GPL */
		if (cfg->scan_req && cancel_delayed_work(&cfg->scan_work))
			schedule_delayed_work(&cfg->scan_work, 0);
		return;
	}
	if (!wlif)
		return;
	dev = wl_cfg_ifdev(wlif);
	vif = dev ? ndev_to_vif(dev) : NULL;
	if (vif && vif->wdev.iftype == NL80211_IFTYPE_STATION) {
		wl_cfg_sta_event(cfg, dev, ev);
		return;
	}
	if (!vif || !vif->ap_up)
		return;

	switch (ev->type) {
	case WLC_E_ASSOC_IND:
	case WLC_E_REASSOC_IND:
		if (ev->status)
			break;
		sinfo = kzalloc(sizeof(*sinfo), GFP_ATOMIC);
		if (!sinfo)
			break;
		/* o dado do evento e o corpo IE do (re)assoc request */
		sinfo->assoc_req_ies = ev->data;
		sinfo->assoc_req_ies_len = ev->data ? ev->datalen : 0;
		cfg80211_new_sta(dev, ev->addr, sinfo, GFP_ATOMIC);
		kfree(sinfo);
		break;
	case WLC_E_DEAUTH:
	case WLC_E_DEAUTH_IND:
	case WLC_E_DISASSOC:
	case WLC_E_DISASSOC_IND:
		cfg80211_del_sta(dev, ev->addr, GFP_ATOMIC);
		wl_wpa3_del_sta(ev->addr);
		break;
	case WLC_E_MIC_ERROR:
		cfg80211_michael_mic_failure(dev, ev->addr,
			(ev->flags & 0x4) ? NL80211_KEYTYPE_GROUP :
			NL80211_KEYTYPE_PAIRWISE, -1, NULL, GFP_ATOMIC);
		break;
	}
}

/* ---------------- attach / detach ---------------- */

static void wl_cfg_event_mask(struct wl_cfg *cfg)
{
	static const u8 evs[] = { WLC_E_DEAUTH, WLC_E_DEAUTH_IND,
		WLC_E_ASSOC_IND, WLC_E_REASSOC_IND, WLC_E_DISASSOC,
		WLC_E_DISASSOC_IND, WLC_E_MIC_ERROR, WLC_E_SCAN_COMPLETE,
		WLC_E_SET_SSID, WLC_E_LINK };
	struct wl_if *p = wl_cfg_primary(cfg->wl);
	u8 mask[WL_EVENTING_MASK_LEN] = { 0 };
	int i;

	wl_cfg_iovar(p, "event_msgs", mask, sizeof(mask), false);
	for (i = 0; i < ARRAY_SIZE(evs); i++)
		mask[evs[i] / 8] |= 1 << (evs[i] % 8);
	wl_cfg_iovar(p, "event_msgs", mask, sizeof(mask), true);
}

int wl_cfg_attach(struct wl_info *wl, struct wl_cfg **cfgp)
{
	struct wiphy *wiphy;
	struct wl_cfg *cfg;
	struct wl_if *p = wl_cfg_primary(wl);
	struct net_device *dev = wl_cfg_ifdev(p);
	int err, i;

	wiphy = wiphy_new(&wl_cfg_ops, sizeof(*cfg));
	if (!wiphy)
		return -ENOMEM;
	cfg = wiphy_priv(wiphy);
	cfg->wiphy = wiphy;
	cfg->wl = wl;

	set_wiphy_dev(wiphy, wl_cfg_device(wl));
	memcpy(wiphy->perm_addr, wl_cfg_hwaddr(wl), ETH_ALEN);
	/*
	 * Enderecos que o nucleo aceita por BSS: o wifi-scripts usa o n-esimo
	 * desta lista para o BSS n quando address_mask nao e dado.
	 */
	memcpy(cfg->addrs[0].addr, wl_cfg_hwaddr(wl), ETH_ALEN);
	for (i = 1; i < WL_CFG_MAX_BSS; i++)
		wl_cfg_bss_mac(cfg, i, cfg->addrs[i].addr);
	wiphy->addresses = cfg->addrs;
	wiphy->n_addresses = WL_CFG_MAX_BSS;
	wiphy->interface_modes = BIT(NL80211_IFTYPE_AP) |
		BIT(NL80211_IFTYPE_STATION);
	wiphy->iface_combinations = wl_if_comb;
	wiphy->n_iface_combinations = ARRAY_SIZE(wl_if_comb);
	wiphy->cipher_suites = wl_cipher_suites;
	wiphy->n_cipher_suites = ARRAY_SIZE(wl_cipher_suites);
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	wiphy->flags |= WIPHY_FLAG_HAVE_AP_SME | WIPHY_FLAG_NETNS_OK |
		WIPHY_FLAG_4ADDR_AP;
	wiphy->ap_sme_capa = 1;
	wiphy->mgmt_stypes = wl_mgmt_stypes;
	wiphy->features |= NL80211_FEATURE_SAE | NL80211_FEATURE_AP_SCAN;
	wiphy->max_scan_ssids = 1;
	INIT_DELAYED_WORK(&cfg->scan_work, wl_cfg_scan_work);
	INIT_DELAYED_WORK(&cfg->sae_work, wl_cfg_sae_work);
	INIT_DELAYED_WORK(&cfg->sta_work, wl_cfg_sta_work);
	wiphy->max_ap_assoc_sta = 128;
	/* sem available_antennas: exigiria set/get_antenna */
	wiphy->reg_notifier = wl_cfg_reg_notifier;

	err = wl_cfg_bands(cfg);
	if (err)
		goto err_bands;

	wl_cfg_event_mask(cfg);

	if (!wl_cfg_vif_alloc(cfg, p, 0, NL80211_IFTYPE_AP)) {
		err = -ENOMEM;
		goto err_bands;
	}

	err = wiphy_register(wiphy);
	if (err)
		goto err_vif;

	*cfgp = cfg;
	for (i = 0; i < WL_CFG_MAX_RADIOS; i++)
		if (!wl_cfgs[i]) {
			wl_cfgs[i] = cfg;
			break;
		}
	netdev_info(dev, "cfg80211: %s (%s%s)\n", wiphy_name(wiphy),
		wiphy->bands[NL80211_BAND_2GHZ] ? "2.4 GHz" : "",
		wiphy->bands[NL80211_BAND_5GHZ] ? "5 GHz" : "");
	return 0;

err_vif:
	dev->ieee80211_ptr = NULL;
	kfree(cfg->vif[0]);
	cfg->vif[0] = NULL;
err_bands:
	kfree(cfg->band2g.channels);
	kfree(cfg->band5g.channels);
	kfree(cfg->band2g.bitrates);
	kfree(cfg->band5g.bitrates);
	wiphy_free(wiphy);
	return err;
}

/* depois de desregistrar todas as netdevs */
void wl_cfg_detach(struct wl_cfg *cfg)
{
	struct wiphy *wiphy;
	int i;

	if (!cfg)
		return;
	wiphy = cfg->wiphy;
	cancel_delayed_work_sync(&cfg->scan_work);
	cancel_delayed_work_sync(&cfg->sta_work);
	cancel_delayed_work_sync(&cfg->sae_work);
	if (cfg->scan_req) {
		struct cfg80211_scan_info info = { .aborted = true };

		cfg80211_scan_done(cfg->scan_req, &info);
		cfg->scan_req = NULL;
	}
	for (i = 0; i < WL_CFG_MAX_RADIOS; i++)
		if (wl_cfgs[i] == cfg)
			wl_cfgs[i] = NULL;
	wiphy_unregister(wiphy);
	kfree(cfg->vif[0]);
	kfree(cfg->band2g.channels);
	kfree(cfg->band5g.channels);
	kfree(cfg->band2g.bitrates);
	kfree(cfg->band5g.bitrates);
	wiphy_free(wiphy);
}
