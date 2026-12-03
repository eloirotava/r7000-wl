// SPDX-License-Identifier: GPL-2.0
/*
 * wl_wpa3.c - SAE (WPA3-Personal) no wl 7.14 sem mexer no codigo do nucleo.
 *
 * O nucleo nao conhece SAE.  O scripts/prep-core.sh redireciona algumas
 * chamadas ENTRE objetos do nucleo para as funcoes wlh_* daqui (objcopy
 * --redefine-sym so nos objetos que chamam); a funcao original continua
 * la e e chamada daqui:
 *
 *  wlc.o        -> wlc_ap_authresp:   Auth SAE vai para o hostapd
 *                                     (cfg80211_rx_mgmt), o resto segue.
 *  wlc_ap.o     -> wlc_sendauth:      cala a resposta do Auth Open
 *                                     sintetico (ver wl_wpa3_sae_done).
 *  wlc_akm_ie.o -> bcmwpa_akm2WPAauth: AKM 8 (SAE) aceito como PSK; o
 *                                     4-way e do hostapd de qualquer modo.
 *  wlc_akm_ie.o -> wlc_iem_add_build_fn_mft: RSN IE (+ RSNXE) de beacon e
 *                                     probe resp passa a ser o do hostapd
 *                                     quando ele pede SAE, MFP ou RSNXE.
 *  wlc_akm_ie.o -> wlc_iem_add_parse_fn_mft: o parser do RSN IE do
 *                                     (Re)Assoc Request so aceita AKM 1/2
 *                                     em linha; com SAE recebe uma copia
 *                                     com AKM 8 -> 2.
 *
 * No Commit o scb do cliente e criado (wlc_scblookup): o wlc_recv acha o
 * bsscfg dos Auth com seq != 1 pelo scb, senao o Confirm e descartado.
 *
 * Os frames de Auth que o hostapd manda (mgmt_tx) saem por
 * wlc_frame_get_mgmt + wlc_sendmgmt.  Quando sai o Confirm com sucesso, um
 * Auth Open sintetico do cliente passa pelo wlc_ap_authresp original: o
 * nucleo cria o scb e marca AUTHENTICATED do jeito dele, e o Assoc Request
 * que vem depois segue o caminho normal (ASSOC_IND -> hostapd -> 4-way).
 *
 * Offsets (wl 7.14.164.18, conferidos na desmontagem):
 *   bsscfg+0   wlc
 *   bsscfg+12  wlcif;  wlcif+12 = fila de tx (qi)
 *   bsscfg+200 BSSID;  bsscfg+206 cur_etheraddr
 *   iem build data: +4 bsscfg, +24 buf, +28 buf_len
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/etherdevice.h>
#include <linux/ieee80211.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "wl_cfg.h"

/* ---------------- nucleo ---------------- */

typedef int (*wl_iem_calc_fn)(void *ctx, void *data);
typedef int (*wl_iem_build_fn)(void *ctx, void *data);
typedef int (*wl_iem_parse_fn)(void *ctx, void *data);

extern int wlc_ap_authresp(void *ap, void *bsscfg, void *hdr, void *body,
	unsigned int body_len, unsigned long a6, unsigned long a7);
extern void *wlc_sendauth(void *bsscfg, void *a1, void *a2, void *a3,
	unsigned long s0, unsigned long s1, unsigned long s2, unsigned long s3,
	unsigned long s4, unsigned long s5);
extern int bcmwpa_akm2WPAauth(u8 *akm, u32 *auth);
extern int wlc_iem_add_parse_fn_mft(void *iem, u16 fstbmp, u8 id,
	wl_iem_parse_fn parse, void *ctx);
extern int wlc_iem_add_build_fn_mft(void *iem, u16 fstbmp, u8 id,
	wl_iem_calc_fn calc, wl_iem_build_fn build, void *ctx);
extern void *wlc_frame_get_mgmt(void *wlc, u16 fc, const u8 *da,
	const u8 *sa, const u8 *bssid, unsigned int body_len, u8 **pbody);
extern int wlc_sendmgmt(void *wlc, void *p, void *qi, void *scb);
extern void *wlc_scblookup(void *wlc, void *bsscfg, const u8 *ea);

/* ganchos (chamados pelo nucleo no lugar dos originais; ver prep-core.sh) */
int wlh_wlc_iem_add_parse_fn_mft(void *iem, u16 fstbmp, u8 id,
	wl_iem_parse_fn parse, void *ctx);
int wlh_bcmwpa_akm2WPAauth(u8 *akm, u32 *auth);
int wlh_wlc_iem_add_build_fn_mft(void *iem, u16 fstbmp, u8 id,
	wl_iem_calc_fn calc, wl_iem_build_fn build, void *ctx);
int wlh_wlc_ap_authresp(void *ap, void *bsscfg, void *hdr, void *body,
	unsigned int body_len, unsigned long a6, unsigned long a7);
void *wlh_wlc_sendauth(void *bsscfg, void *a1, void *a2, void *a3,
	unsigned long s0, unsigned long s1, unsigned long s2, unsigned long s3,
	unsigned long s4, unsigned long s5);

#define BSSCFG_WLC(c)		(*(void **)(c))
#define BSSCFG_WLCIF(c)		(*(void **)((u8 *)(c) + 12))
#define BSSCFG_BSSID(c)		((u8 *)(c) + 200)
#define BSSCFG_ADDR(c)		((u8 *)(c) + 206)
#define WLCIF_QI(i)		(*(void **)((u8 *)(i) + 12))
#define IEM_DATA_CFG(d)		(*(void **)((u8 *)(d) + 4))
#define IEM_DATA_BUF(d)		(*(u8 **)((u8 *)(d) + 24))
#define IEM_DATA_LEN(d)		(*(unsigned int *)((u8 *)(d) + 28))
#define IEM_PDATA_IE(d)		(*(u8 **)((u8 *)(d) + 12))
#define FST_ASSOC_REASSOC_REQ	0x5

#define WLAN_AUTH_SAE_ALG	3
#define FST_BCN_PRBRSP		0x120	/* bits de beacon e probe resp */
#define WPA2_AUTH_PSK_BIT	0x80

/* ---------------- estado por BSS ---------------- */

#define WPA3_MAX_BSS	16

struct wpa3_bss {
	void	*bsscfg;
	/* RSN IE (+ RSNXE) do hostapd; rsn_len 0 = usa o do nucleo */
	u8	rsn[2 * (2 + 255)];
	u16	rsn_len;
	/* ultimo Auth SAE recebido: contexto do wlc_ap_authresp */
	void		*ap;
	unsigned long	a6, a7;
};

static struct wpa3_bss wpa3_bss[WPA3_MAX_BSS];
static DEFINE_SPINLOCK(wpa3_lock);	/* so para a tabela */
static bool wpa3_mute_auth;		/* dentro do Auth Open sintetico */

static bool wpa3_debug;
module_param(wpa3_debug, bool, 0644);
MODULE_PARM_DESC(wpa3_debug, "loga os frames de Auth SAE e o tx de gerencia");

static wl_iem_parse_fn orig_arq_rsn_parse;
static wl_iem_calc_fn orig_rsn_calc;
static wl_iem_build_fn orig_rsn_build;

static struct wpa3_bss *wpa3_find(void *bsscfg, bool create)
{
	int i, free = -1;

	for (i = 0; i < WPA3_MAX_BSS; i++) {
		if (wpa3_bss[i].bsscfg == bsscfg)
			return &wpa3_bss[i];
		if (!wpa3_bss[i].bsscfg && free < 0)
			free = i;
	}
	if (!create || free < 0)
		return NULL;
	memset(&wpa3_bss[free], 0, sizeof(wpa3_bss[free]));
	wpa3_bss[free].bsscfg = bsscfg;
	return &wpa3_bss[free];
}

void wl_wpa3_set_rsn(void *bsscfg, const u8 *ies, size_t len)
{
	struct wpa3_bss *b;
	unsigned long flags;

	if (len > sizeof(b->rsn))
		len = 0;
	spin_lock_irqsave(&wpa3_lock, flags);
	b = wpa3_find(bsscfg, len != 0);
	if (b) {
		memcpy(b->rsn, ies, len);
		b->rsn_len = len;
	}
	spin_unlock_irqrestore(&wpa3_lock, flags);
}

void wl_wpa3_forget(void *bsscfg)
{
	struct wpa3_bss *b;
	unsigned long flags;

	spin_lock_irqsave(&wpa3_lock, flags);
	b = wpa3_find(bsscfg, false);
	if (b)
		memset(b, 0, sizeof(*b));
	spin_unlock_irqrestore(&wpa3_lock, flags);
}

/* ---------------- ganchos ---------------- */

int wlh_bcmwpa_akm2WPAauth(u8 *akm, u32 *auth)
{
	static const u8 rsn_oui[3] = { 0x00, 0x0f, 0xac };

	if (!memcmp(akm, rsn_oui, 3) && akm[3] == 8) {
		/* SAE: para o nucleo e um PSK; quem negocia e o hostapd */
		*auth = WPA2_AUTH_PSK_BIT;
		return 1;
	}
	return bcmwpa_akm2WPAauth(akm, auth);
}

static int wpa3_rsn_calc(void *ctx, void *data)
{
	struct wpa3_bss *b = wpa3_find(IEM_DATA_CFG(data), false);

	if (b && b->rsn_len)
		return b->rsn_len;
	return orig_rsn_calc(ctx, data);
}

static int wpa3_rsn_build(void *ctx, void *data)
{
	struct wpa3_bss *b = wpa3_find(IEM_DATA_CFG(data), false);

	if (b && b->rsn_len) {
		if (IEM_DATA_LEN(data) < b->rsn_len)
			return -1;	/* BCME_ERROR */
		memcpy(IEM_DATA_BUF(data), b->rsn, b->rsn_len);
		return 0;
	}
	return orig_rsn_build(ctx, data);
}

int wlh_wlc_iem_add_build_fn_mft(void *iem, u16 fstbmp, u8 id,
	wl_iem_calc_fn calc, wl_iem_build_fn build, void *ctx)
{
	if (id == WLAN_EID_RSN && fstbmp == FST_BCN_PRBRSP) {
		/* as mesmas funcoes para todos os radios; ctx e por radio */
		orig_rsn_calc = calc;
		orig_rsn_build = build;
		calc = wpa3_rsn_calc;
		build = wpa3_rsn_build;
	}
	return wlc_iem_add_build_fn_mft(iem, fstbmp, id, calc, build, ctx);
}

/*
 * Parse do RSN IE do (Re)Assoc Request: o nucleo testa o tipo de AKM em
 * linha (so 1 e 2) antes do bcmwpa_akm2WPAauth.  Com SAE ele recebe uma
 * copia com AKM 8 -> 2; o hostapd ve o IE original (o ASSOC_IND leva o
 * corpo do frame).
 */
static int wpa3_arq_rsn_parse(void *ctx, void *data)
{
	static const u8 sae[4] = { 0x00, 0x0f, 0xac, 0x08 };
	u8 *ie = IEM_PDATA_IE(data), copy[2 + 255];
	bool found = false;
	int i, ret;

	if (!ie || ie[1] < 2 + 4 + 2 + 4 + 2 + 4)
		return orig_arq_rsn_parse(ctx, data);
	memcpy(copy, ie, 2 + ie[1]);
	for (i = 2; i + 4 <= 2 + ie[1]; i++)
		if (!memcmp(copy + i, sae, 4)) {
			copy[i + 3] = 0x02;
			found = true;
		}
	if (!found)
		return orig_arq_rsn_parse(ctx, data);
	IEM_PDATA_IE(data) = copy;
	ret = orig_arq_rsn_parse(ctx, data);
	IEM_PDATA_IE(data) = ie;
	return ret;
}

int wlh_wlc_iem_add_parse_fn_mft(void *iem, u16 fstbmp, u8 id,
	wl_iem_parse_fn parse, void *ctx)
{
	if (id == WLAN_EID_RSN && fstbmp == FST_ASSOC_REASSOC_REQ) {
		orig_arq_rsn_parse = parse;
		parse = wpa3_arq_rsn_parse;
	}
	return wlc_iem_add_parse_fn_mft(iem, fstbmp, id, parse, ctx);
}

int wlh_wlc_ap_authresp(void *ap, void *bsscfg, void *hdr, void *body,
	unsigned int body_len, unsigned long a6, unsigned long a7)
{
	struct wpa3_bss *b;
	u8 *frame;

	if (body_len < 6 || get_unaligned_le16(body) != WLAN_AUTH_SAE_ALG)
		return wlc_ap_authresp(ap, bsscfg, hdr, body, body_len, a6, a7);

	if (wpa3_debug)
		pr_info("wl_wpa3: rx auth SAE de %pM seq %u status %u len %u\n",
			(u8 *)hdr + 10, get_unaligned_le16((u8 *)body + 2),
			get_unaligned_le16((u8 *)body + 4), body_len);
	/*
	 * O wlc_recv acha o bsscfg dos Auth com seq != 1 (o Confirm) pelo scb
	 * do cliente; como o Commit nao passou pelo nucleo, cria o scb aqui
	 * (sem estado: e o que o nucleo faria ao receber o Commit).
	 */
	if (get_unaligned_le16((u8 *)body + 2) == 1 &&
	    !wlc_scblookup(BSSCFG_WLC(bsscfg), bsscfg, (u8 *)hdr + 10))
		return 0;
	b = wpa3_find(bsscfg, true);
	if (b) {
		b->ap = ap;
		b->a6 = a6;
		b->a7 = a7;
	}
	frame = kmalloc(24 + body_len, GFP_ATOMIC);
	if (!frame)
		return 0;
	memcpy(frame, hdr, 24);
	memcpy(frame + 24, body, body_len);
	wl_cfg_rx_mgmt(bsscfg, frame, 24 + body_len);
	kfree(frame);
	return 0;
}

void *wlh_wlc_sendauth(void *bsscfg, void *a1, void *a2, void *a3,
	unsigned long s0, unsigned long s1, unsigned long s2, unsigned long s3,
	unsigned long s4, unsigned long s5)
{
	if (wpa3_mute_auth)
		return NULL;
	return wlc_sendauth(bsscfg, a1, a2, a3, s0, s1, s2, s3, s4, s5);
}

/* ---------------- tx (com a trava do nucleo) ---------------- */

/* Auth Open sintetico: o nucleo registra o cliente como autenticado */
static void wpa3_sae_done(void *bsscfg, const u8 *sta)
{
	struct wpa3_bss *b = wpa3_find(bsscfg, false);
	struct ieee80211_hdr_3addr h = { 0 };
	u8 body[6] = { 0, 0, 1, 0, 0, 0 };	/* open, seq 1, status 0 */

	if (!b || !b->ap)
		return;
	h.frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
		IEEE80211_STYPE_AUTH);
	memcpy(h.addr1, BSSCFG_ADDR(bsscfg), ETH_ALEN);
	memcpy(h.addr2, sta, ETH_ALEN);
	memcpy(h.addr3, BSSCFG_BSSID(bsscfg), ETH_ALEN);

	if (wpa3_debug)
		pr_info("wl_wpa3: SAE ok, Auth Open sintetico de %pM\n", sta);
	wpa3_mute_auth = true;
	wlc_ap_authresp(b->ap, bsscfg, &h, body, sizeof(body), b->a6, b->a7);
	wpa3_mute_auth = false;
}

/* frame 802.11 completo do hostapd -> ar.  Chamar com a trava do nucleo. */
int wl_wpa3_mgmt_tx(void *bsscfg, const u8 *buf, size_t len)
{
	const struct ieee80211_mgmt *m = (const void *)buf;
	void *wlc = BSSCFG_WLC(bsscfg), *wlcif = BSSCFG_WLCIF(bsscfg);
	void *p, *qi = NULL;
	u8 *body;
	size_t blen;

	if (len < 24)
		return -EINVAL;
	blen = len - 24;
	if (wpa3_debug)
		pr_info("wl_wpa3: tx fc 0x%04x para %pM len %zu\n",
			le16_to_cpu(m->frame_control), m->da, len);
	p = wlc_frame_get_mgmt(wlc, le16_to_cpu(m->frame_control), m->da,
		m->sa, m->bssid, blen, &body);
	if (!p)
		return -ENOMEM;
	memcpy(body, buf + 24, blen);
	if (wlcif)
		qi = WLCIF_QI(wlcif);
	if (!qi)
		return -ENODEV;	/* p fica com o nucleo: nao acontece na pratica */
	wlc_sendmgmt(wlc, p, qi, NULL);

	if (ieee80211_is_auth(m->frame_control) && len >= 24 + 6 &&
	    le16_to_cpu(m->u.auth.auth_alg) == WLAN_AUTH_SAE_ALG &&
	    le16_to_cpu(m->u.auth.auth_transaction) == 2 &&
	    m->u.auth.status_code == 0)
		wpa3_sae_done(bsscfg, m->da);
	return 0;
}
