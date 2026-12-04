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
static void *wl_pmf_protect(void *wlc, void *osh, void *p);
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

/*
 * RSN IE do (Re)Assoc Request do cliente: com SAE, o do wpa_supplicant
 * (AKM SAE, MFP, PMKID), guardado pela casca no bsscfg do cliente.
 */
static wl_iem_calc_fn orig_sta_rsn_calc;
static wl_iem_build_fn orig_sta_rsn_build;

static int wpa3_sta_rsn_calc(void *ctx, void *data)
{
	struct wpa3_bss *b = wpa3_find(IEM_DATA_CFG(data), false);

	if (b && b->rsn_len)
		return b->rsn_len;
	return orig_sta_rsn_calc(ctx, data);
}

static int wpa3_sta_rsn_build(void *ctx, void *data)
{
	struct wpa3_bss *b = wpa3_find(IEM_DATA_CFG(data), false);

	if (b && b->rsn_len) {
		if (IEM_DATA_LEN(data) < b->rsn_len)
			return -1;
		memcpy(IEM_DATA_BUF(data), b->rsn, b->rsn_len);
		return 0;
	}
	return orig_sta_rsn_build(ctx, data);
}

int wlh_wlc_iem_add_build_fn_mft(void *iem, u16 fstbmp, u8 id,
	wl_iem_calc_fn calc, wl_iem_build_fn build, void *ctx)
{
	if (id == WLAN_EID_RSN)
		pr_info("wl_wpa3: RSN build fst 0x%x %ps\n", fstbmp, build);
	if (id == WLAN_EID_RSN && (fstbmp & FST_ASSOC_REASSOC_REQ) &&
	    !(fstbmp & FST_BCN_PRBRSP) &&
	    (!orig_sta_rsn_build || orig_sta_rsn_build == build)) {
		orig_sta_rsn_calc = calc;
		orig_sta_rsn_build = build;
		calc = wpa3_sta_rsn_calc;
		build = wpa3_sta_rsn_build;
	}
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
/*
 * sae_dbg (diagnostico do SAE como cliente): bit 0 = nao fixa o canal do
 * AP antes do SAE; bit 1 = Auth do cliente sem scb (como no AP); bit 2 =
 * descarta o tx do cliente; bit 3 = sem connect_result na falha do SAE;
 * bit 4 = nao repassa os Auth recebidos.
 */
unsigned int wl_sae_dbg;
module_param_named(sae_dbg, wl_sae_dbg, uint, 0644);

static int wl_mgmt_tx(void *bsscfg, const u8 *buf, size_t len, bool sta);

int wl_wpa3_mgmt_tx(void *bsscfg, const u8 *buf, size_t len)
{
	return wl_mgmt_tx(bsscfg, buf, len, false);
}

/* cliente sem associacao: o scb do AP vem do nucleo (wlc_scblookup) */
int wl_wpa3_mgmt_tx_sta(void *bsscfg, const u8 *buf, size_t len)
{
	if (wl_sae_dbg & 4)
		return 0;
	return wl_mgmt_tx(bsscfg, buf, len, !(wl_sae_dbg & 2));
}

static int wl_mgmt_tx(void *bsscfg, const u8 *buf, size_t len, bool sta)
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
	wlc_sendmgmt(wlc, wl_pmf_protect(wlc, ((void **)wlc)[1], p), qi,
		sta && !is_multicast_ether_addr(m->da) ?
		wlc_scblookup(wlc, bsscfg, m->da) : NULL);

	if (ieee80211_is_auth(m->frame_control) && len >= 24 + 6 &&
	    le16_to_cpu(m->u.auth.auth_alg) == WLAN_AUTH_SAE_ALG &&
	    le16_to_cpu(m->u.auth.auth_transaction) == 2 &&
	    m->u.auth.status_code == 0)
		wpa3_sae_done(bsscfg, m->da);
	return 0;
}

/*
 * ---------------- PMF (802.11w) para frames unicast ----------------
 * O nucleo 7.14 nao tem MFP.  Com WPA3 o cliente cifra os Action
 * "robustos" (ADDBA/DELBA inclusive) e o deauth/disassoc: sem decifrar,
 * o wlc_recv le o cabecalho CCMP como categoria e o Block Ack nunca e
 * negociado (sem A-MPDU, ~20 Mbit/s).  Aqui o CCMP de gerencia e feito
 * em software com o AES do bcmcrypto do proprio nucleo:
 *   rx: wlh_skb_pull (wl_pkt.c, so no wlc.o) -> wl_wpa3_rx_mgmt
 *   tx: wlh_wlc_sendmgmt (objetos de AMPDU) e mgmt_tx -> wl_pmf_protect
 * A PTK vem do add_key; o PN de gerencia e proprio (o receptor tem
 * contador de replay separado para gerencia).  BIP (grupo) ainda nao.
 */

struct wl_pkt;
extern u8 *wlp_data_of(struct wl_pkt *p);
extern unsigned int wlp_len_of(struct wl_pkt *p);
extern int rijndaelKeySetupEnc(u32 rk[], const u8 key[], int bits);
extern int aes_ccm_encrypt(unsigned int *rk, const size_t key_len,
	const u8 *nonce, const size_t aad_len, const u8 *aad,
	const size_t data_len, const u8 *ptxt, u8 *ctxt, u8 *mac);
extern int aes_ccm_decrypt(unsigned int *rk, const size_t key_len,
	const u8 *nonce, const size_t aad_len, const u8 *aad,
	const size_t data_len, const u8 *ctxt, u8 *ptxt);
extern void osl_pktfree(void *osh, void *p, bool send);

#define PMF_MAX		32
#define PMF_BODY_MAX	512

struct wl_pmf_sta {
	bool	used;
	bool	mfp;		/* hostapd: NL80211_STA_FLAG_MFP */
	bool	key;
	u8	ea[ETH_ALEN];
	u32	rk[4 * (14 + 1)];
	u64	tx_pn;
	u64	rx_pn;
};

static struct wl_pmf_sta wl_pmf[PMF_MAX];
static DEFINE_SPINLOCK(wl_pmf_lock);
static unsigned long wl_pmf_rx_ok, wl_pmf_rx_bad, wl_pmf_tx;

static struct wl_pmf_sta *wl_pmf_find(const u8 *ea, bool create)
{
	struct wl_pmf_sta *free = NULL;
	int i;

	for (i = 0; i < PMF_MAX; i++) {
		if (wl_pmf[i].used && ether_addr_equal(wl_pmf[i].ea, ea))
			return &wl_pmf[i];
		if (!wl_pmf[i].used && !free)
			free = &wl_pmf[i];
	}
	if (!create || !free)
		return NULL;
	memset(free, 0, sizeof(*free));
	free->used = true;
	memcpy(free->ea, ea, ETH_ALEN);
	return free;
}

void wl_wpa3_set_ptk(const u8 *ea, const u8 *tk, size_t len)
{
	struct wl_pmf_sta *s;
	unsigned long fl;

	spin_lock_irqsave(&wl_pmf_lock, fl);
	s = wl_pmf_find(ea, true);
	if (s) {
		s->key = len == 16;
		if (s->key)
			rijndaelKeySetupEnc(s->rk, tk, 128);
		s->tx_pn = 0;
		s->rx_pn = 0;
	}
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
}

void wl_wpa3_set_mfp(const u8 *ea, bool mfp)
{
	struct wl_pmf_sta *s;
	unsigned long fl;

	spin_lock_irqsave(&wl_pmf_lock, fl);
	s = wl_pmf_find(ea, mfp);
	if (s)
		s->mfp = mfp;
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
}

void wl_wpa3_del_sta(const u8 *ea)
{
	struct wl_pmf_sta *s;
	unsigned long fl;

	spin_lock_irqsave(&wl_pmf_lock, fl);
	s = wl_pmf_find(ea, false);
	if (s)
		memset(s, 0, sizeof(*s));
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
}

/* nonce e AAD do CCMP de gerencia (802.11-2016 12.5.3.3.3/4) */
static void wl_pmf_params(const u8 *h, u64 pn, u8 *nonce, u8 *aad)
{
	int i;

	nonce[0] = 0x10;			/* gerencia, prioridade 0 */
	memcpy(nonce + 1, h + 10, ETH_ALEN);	/* A2 */
	for (i = 0; i < 6; i++)
		nonce[7 + i] = pn >> (8 * (5 - i));
	aad[0] = h[0];				/* gerencia: subtipo fica */
	aad[1] = (h[1] & ~(0x08 | 0x10 | 0x20)) | 0x40;
	memcpy(aad + 2, h + 4, 18);		/* A1 A2 A3 */
	aad[20] = h[22] & 0x0f;			/* so o fragmento */
	aad[21] = 0;
}

/* deauth, disassoc e Action (com ou sem ack) */
static bool wl_pmf_subtype(u8 fc0)
{
	u8 st = fc0 & 0xf0;

	return (fc0 & 0x0c) == 0 &&
		(st == 0xa0 || st == 0xc0 || st == 0xd0 || st == 0xe0);
}

/* categorias de Action que nao sao "robustas" (vao em claro) */
static bool wl_pmf_robust_cat(u8 cat)
{
	switch (cat & 0x7f) {
	case 4: case 7: case 11: case 15: case 20: case 21: case 22: case 127:
		return false;
	}
	return true;
}

/*
 * f: cabecalho(24) | CCMP(8) | cifrado | MIC(8) | FCS(4) (o wlc_recv
 * recebe com FCS e o tira depois).  Sucesso: devolve 1 com o corpo em
 * claro logo apos o cabecalho (que fica no lugar: o wlc_recv guarda o
 * ponteiro) e sem o bit Protected; quem chama encurta o fim em 16.
 */
int wl_wpa3_rx_mgmt(u8 *f, unsigned int len);

int wl_wpa3_rx_mgmt(u8 *f, unsigned int len)
{
	u8 nonce[13], aad[22], pt[PMF_BODY_MAX + 8];
	struct wl_pmf_sta *s;
	unsigned int dl = len - 32 - 4;		/* sem o FCS */
	unsigned long fl;
	u64 pn;
	int ret = 0;

	if (len < 32 + 4 + 8 || !wl_pmf_subtype(f[0]) ||
	    is_multicast_ether_addr(f + 4) || dl > PMF_BODY_MAX + 8 || !(f[27] & 0x20))
		return 0;
	pn = (u64)f[24] | (u64)f[25] << 8 | (u64)f[28] << 16 |
		(u64)f[29] << 24 | (u64)f[30] << 32 | (u64)f[31] << 40;

	spin_lock_irqsave(&wl_pmf_lock, fl);
	s = wl_pmf_find(f + 10, false);
	if (!s || !s->key)
		goto out;
	wl_pmf_params(f, pn, nonce, aad);
	if (aes_ccm_decrypt(s->rk, 16, nonce, sizeof(aad), aad, dl, f + 32,
	    pt) || pn <= s->rx_pn) {
		wl_pmf_rx_bad++;
		ret = -1;
		goto out;
	}
	s->rx_pn = pn;
	s->mfp = true;
	wl_pmf_rx_ok++;
	memcpy(f + 24, pt, dl - 8);
	f[1] &= ~0x40;
	ret = 1;
out:
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
	if (wpa3_debug && ret)
		pr_info("wl pmf: rx st 0x%02x cat %u len %u %s\n",
			f[0], ret > 0 ? f[24] : 255, dl,
			ret > 0 ? "ok" : "falhou");
	return ret;
}

/*
 * Se o destino usa PMF e o frame deve ser protegido, devolve um pacote
 * novo (cifrado) no lugar de p, que e liberado.  Senao devolve p.
 */
static void *wl_bip_protect(void *wlc, void *osh, void *p, u8 *h,
	unsigned int bl);

static void *wl_pmf_protect(void *wlc, void *osh, void *p)
{
	u8 nonce[13], aad[22], *h = wlp_data_of(p), *body;
	unsigned int len = wlp_len_of(p), bl;
	struct wl_pmf_sta *s;
	unsigned long fl;
	void *np;
	u64 pn;

	if (len < 24 || !wl_pmf_subtype(h[0]) || (h[1] & 0x40))
		return p;
	bl = len - 24;
	if (bl > PMF_BODY_MAX ||
	    ((h[0] & 0xf0) >= 0xd0 && (!bl || !wl_pmf_robust_cat(h[24]))))
		return p;
	/* grupo: BIP (MMIE), sem cifrar */
	if (is_multicast_ether_addr(h + 4))
		return wl_bip_protect(wlc, osh, p, h, bl);

	spin_lock_irqsave(&wl_pmf_lock, fl);
	s = wl_pmf_find(h + 4, false);
	if (!s || !s->mfp || !s->key) {
		spin_unlock_irqrestore(&wl_pmf_lock, fl);
		return p;
	}
	pn = ++s->tx_pn;
	spin_unlock_irqrestore(&wl_pmf_lock, fl);

	np = wlc_frame_get_mgmt(wlc, get_unaligned_le16(h) | 0x4000, h + 4,
		h + 10, h + 16, bl + 16, &body);
	if (!np)
		return p;
	body[0] = pn;
	body[1] = pn >> 8;
	body[2] = 0;
	body[3] = 0x20;				/* ExtIV, keyid 0 */
	body[4] = pn >> 16;
	body[5] = pn >> 24;
	body[6] = pn >> 32;
	body[7] = pn >> 40;
	wl_pmf_params(wlp_data_of(np), pn, nonce, aad);
	spin_lock_irqsave(&wl_pmf_lock, fl);
	aes_ccm_encrypt(s->rk, 16, nonce, sizeof(aad), aad, bl, h + 24,
		body + 8, body + 8 + bl);
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
	wl_pmf_tx++;
	if (wpa3_debug)
		pr_info("wl pmf: tx %pM st 0x%02x cat %u\n", h + 4, h[0],
			bl ? h[24] : 255);
	osl_pktfree(osh, p, false);
	return np;
}

/* gancho de wlc_sendmgmt (wlc_ampdu_cmn.o, wlc_ampdu_rx.o) */
int wlh_wlc_sendmgmt(void *wlc, void *p, void *qi, void *scb);

int wlh_wlc_sendmgmt(void *wlc, void *p, void *qi, void *scb)
{
	/* wlc_info +4: osh (ver wlc_send_action_err) */
	return wlc_sendmgmt(wlc, wl_pmf_protect(wlc, ((void **)wlc)[1], p),
		qi, scb);
}

static int wl_pmf_stats_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "rx_ok %lu rx_falha %lu tx %lu\n",
		wl_pmf_rx_ok, wl_pmf_rx_bad, wl_pmf_tx);
}

static const struct kernel_param_ops wl_pmf_stats_ops = {
	.get = wl_pmf_stats_get,
};
module_param_cb(pmf_stats, &wl_pmf_stats_ops, NULL, 0444);

/* diagnostico: o que o wlc_recv entrega ao despacho do Block Ack */
extern void wlc_frameaction_ampdu(void *wlc, void *scb, void *hdr, u8 *body,
	int body_len);
void wlh_wlc_frameaction_ampdu(void *wlc, void *scb, void *hdr, u8 *body,
	int body_len);

void wlh_wlc_frameaction_ampdu(void *wlc, void *scb, void *hdr, u8 *body,
	int body_len)
{
	if (wpa3_debug)
		pr_info("wl pmf: ampdu scb %p body +%td len %d %*ph\n",
			scb, body - (u8 *)hdr, body_len,
			min(body_len, 12), body);
	wlc_frameaction_ampdu(wlc, scb, hdr, body, body_len);
}

/*
 * ---------------- BIP (gerencia de grupo, 802.11w) ----------------
 * Deauth/disassoc/Action robusto com destino de grupo leva o MMIE
 * (BIP-CMAC-128) com a IGTK do hostapd.  AES-CMAC do bcmcrypto.
 * Usado no wl_pmf_protect (mgmt_tx e ganchos de wlc_sendmgmt).
 */

extern void aes_cmac_calc(const u8 *data, const size_t data_length,
	const u8 *mic_key, const size_t key_len, u8 *mic, const size_t mic_len);

#define BIP_MAX		8
#define MMIE_LEN	18	/* id, len, keyid(2), IPN(6), MIC(8) */

struct wl_bip {
	bool	used;
	u8	bss[ETH_ALEN];
	u16	idx;
	u8	key[16];
	u64	ipn;
};

static struct wl_bip wl_bips[BIP_MAX];

/* bss: endereco do BSS (SA/A3 dos frames do AP); seq: IPN atual (LE) */
void wl_wpa3_set_igtk(const u8 *bss, u16 idx, const u8 *key, size_t len,
	const u8 *seq, size_t seq_len)
{
	struct wl_bip *b = NULL;
	unsigned long fl;
	int i;

	if (len != 16)
		return;
	spin_lock_irqsave(&wl_pmf_lock, fl);
	for (i = 0; i < BIP_MAX; i++)
		if (wl_bips[i].used && ether_addr_equal(wl_bips[i].bss, bss))
			b = &wl_bips[i];
	for (i = 0; !b && i < BIP_MAX; i++)
		if (!wl_bips[i].used)
			b = &wl_bips[i];
	if (b) {
		b->used = true;
		memcpy(b->bss, bss, ETH_ALEN);
		b->idx = idx;
		memcpy(b->key, key, 16);
		b->ipn = 0;
		for (i = 0; seq && i < seq_len && i < 6; i++)
			b->ipn |= (u64)seq[i] << (8 * i);
	}
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
}

void wl_wpa3_del_igtk(const u8 *bss)
{
	unsigned long fl;
	int i;

	spin_lock_irqsave(&wl_pmf_lock, fl);
	for (i = 0; i < BIP_MAX; i++)
		if (wl_bips[i].used && ether_addr_equal(wl_bips[i].bss, bss))
			memset(&wl_bips[i], 0, sizeof(wl_bips[i]));
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
}

/* frame de grupo h (cabecalho + corpo de bl bytes) -> pacote novo com MMIE */
static void *wl_bip_protect(void *wlc, void *osh, void *p, u8 *h,
	unsigned int bl)
{
	u8 buf[20 + PMF_BODY_MAX + MMIE_LEN], *body, *mmie;
	struct wl_bip *b = NULL;
	unsigned long fl;
	void *np;
	u64 ipn;
	u16 idx;
	u8 key[16];
	int i;

	spin_lock_irqsave(&wl_pmf_lock, fl);
	for (i = 0; i < BIP_MAX; i++)
		if (wl_bips[i].used && ether_addr_equal(wl_bips[i].bss, h + 10))
			b = &wl_bips[i];
	if (b) {
		ipn = ++b->ipn;
		idx = b->idx;
		memcpy(key, b->key, 16);
	}
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
	if (!b)
		return p;

	np = wlc_frame_get_mgmt(wlc, get_unaligned_le16(h), h + 4, h + 10,
		h + 16, bl + MMIE_LEN, &body);
	if (!np)
		return p;
	memcpy(body, h + 24, bl);
	mmie = body + bl;
	mmie[0] = WLAN_EID_MMIE;
	mmie[1] = 16;
	put_unaligned_le16(idx, mmie + 2);
	for (i = 0; i < 6; i++)
		mmie[4 + i] = ipn >> (8 * i);
	memset(mmie + 10, 0, 8);

	/* AAD: FC sem retry/pm/moredata, A1 A2 A3; depois o corpo + MMIE */
	buf[0] = h[0];
	buf[1] = h[1] & ~(0x08 | 0x10 | 0x20);
	memcpy(buf + 2, h + 4, 18);
	memcpy(buf + 20, body, bl + MMIE_LEN);
	aes_cmac_calc(buf, 20 + bl + MMIE_LEN, key, 16, mmie + 10, 8);
	memzero_explicit(key, sizeof(key));

	wl_pmf_tx++;
	if (wpa3_debug)
		pr_info("wl pmf: bip st 0x%02x idx %u ipn %llu\n", h[0], idx,
			(unsigned long long)ipn);
	osl_pktfree(osh, p, false);
	return np;
}

/*
 * deauth/disassoc protegido mandado pela casca: o do nucleo sai em
 * claro (wlc_senddeauth -> wlc_queue_80211_frag, sem gancho possivel) e o
 * cliente com PMF o ignora.  da NULL = todos (BIP).
 */
int wl_wpa3_send_deauth(void *bsscfg, const u8 *da, u16 reason, bool disassoc)
{
	const u8 *bss = (u8 *)bsscfg + 206;
	struct wl_pmf_sta *st;
	unsigned long fl;
	bool ok = false;
	u8 f[26];
	int i;

	/* so quando o protegido faz diferenca (senao o do nucleo basta) */
	spin_lock_irqsave(&wl_pmf_lock, fl);
	if (da) {
		st = wl_pmf_find(da, false);
		ok = st && st->mfp && st->key;
	} else {
		for (i = 0; i < BIP_MAX; i++)
			if (wl_bips[i].used && ether_addr_equal(wl_bips[i].bss, bss))
				ok = true;
	}
	spin_unlock_irqrestore(&wl_pmf_lock, fl);
	if (!ok)
		return 0;

	put_unaligned_le16(disassoc ? IEEE80211_STYPE_DISASSOC :
		IEEE80211_STYPE_DEAUTH, f);
	put_unaligned_le16(0, f + 2);
	if (da)
		memcpy(f + 4, da, ETH_ALEN);
	else
		eth_broadcast_addr(f + 4);
	memcpy(f + 10, bss, ETH_ALEN);
	memcpy(f + 16, (u8 *)bsscfg + 200, ETH_ALEN);
	put_unaligned_le16(0, f + 22);
	put_unaligned_le16(reason, f + 24);
	return wl_wpa3_mgmt_tx(bsscfg, f, sizeof(f));
}
