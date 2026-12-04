// SPDX-License-Identifier: GPL-2.0
/*
 * wl_linux.c - camada de SO para o nucleo binario do wl Broadcom
 * 7.14.164.18 no Linux 6.12 (OpenWrt bcm53xx, Netgear R7000).
 *
 * Reescrita a partir do contrato observado no wl_linux.o do DD-WRT;
 * a estrutura segue a do wl_linux.c do broadcom-sta.  O nucleo so ve
 * wl_info/wl_if como ponteiros opacos.
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/interrupt.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/slab.h>

#include <typedefs.h>
#include <bcmdefs.h>
#include <osl.h>
#include <bcmutils.h>
#include <wlioctl.h>

#include "wl_abi.h"
#include "wl_shim.h"
#include "wl_cfg.h"

/*
 * cfg80211=1 (padrao): o radio aparece como phy nl80211 e e configurado
 * pelo hostapd/netifd do OpenWrt (wl_cfg80211.c).  cfg80211=0: modo
 * antigo, interface wlN crua para o utilitario wl + nas (broadcom.sh).
 */
bool wl_cfg80211_mode = true;
module_param_named(cfg80211, wl_cfg80211_mode, bool, 0444);
MODULE_PARM_DESC(cfg80211, "registra os radios no cfg80211 (1) ou so o modo wl/nas (0)");

#define WL_DRV_NAME	"wl"
#define WL_VERSION_STR	"7.14.164.18 (r692288)"
#define WL_IOCTL_MAXLEN	8192
#define WL_IO_REGSIZE	0x4000

struct wl_timer {
	struct timer_list	timer;
	struct wl_info		*wl;
	void			(*fn)(void *arg);
	void			*arg;
	uint			ms;
	bool			periodic;
	bool			set;
	struct wl_timer		*next;
	const char		*name;
};

struct wl_if {
	struct wl_info		*wl;
	struct wlc_if		*wlcif;
	struct net_device	*dev;
	struct wl_if		*next;
	uint			unit;
	bool			registered;
	bool			dead;		/* wl_del_if: o nucleo ja largou */
	bool			work_active;	/* reg_work agendado/rodando (WL_LOCK) */
	bool			cfg_owned;	/* netdev registrada pelo cfg80211 */
	struct work_struct	reg_work;
	char			name[IFNAMSIZ];
};

struct wl_info {
	wlc_pub_t		*pub;
	struct wlc_info		*wlc;
	osl_t			*osh;
	struct pci_dev		*pdev;
	struct net_device	*dev;		/* interface primaria */
	struct wl_if		*iflist;
	struct wl_timer		*timers;
	void __iomem		*regsva;
	uint			unit;
	int			irq;
	bool			irq_ok;

	spinlock_t		lock;		/* WL_LOCK: contexto do nucleo */
	spinlock_t		isr_lock;	/* WL_ISRLOCK */
	struct tasklet_struct	dpc_tasklet;
	bool			resched;
	int			dpc_info;	/* wlc_dpc_info (processed) */
	struct mutex		perimeter;	/* ioctls que dormem */

	struct wl_cfg		*cfg;		/* NULL no modo wl/nas */
	struct wl_if		*primary;	/* wl_if do bsscfg 0 */
	/* wl_cfg_vif_create: a wl_add_if que o nucleo chamar e desta criacao */
	const char		*cfg_newname;
	struct wl_if		*cfg_newif;
};

static uint wl_units;

/*
 * O nucleo binario acessa o pacote por offset fixo (ABI do kernel 4.4 do
 * DD-WRT): ele e o codigo Broadcom trabalham com a imitacao struct wl_pkt
 * (wl_pkt.h, offsets conferidos la); o sk_buff do kernel fica intacto.
 */

#define WL_LOCK(wl)	spin_lock_bh(&(wl)->lock)
#define WL_UNLOCK(wl)	spin_unlock_bh(&(wl)->lock)

struct wl_netpriv {
	struct wl_if	*wlif;
};

static inline struct wl_if *dev_wlif(struct net_device *dev)
{
	return ((struct wl_netpriv *)netdev_priv(dev))->wlif;
}

/* ---------------- callbacks exigidos pelo nucleo ---------------- */

void wl_init(struct wl_info *wl)
{
	wl_reset(wl);
	wlc_init(wl->wlc);
}

uint wl_reset(struct wl_info *wl)
{
	wlc_reset(wl->wlc);
	wl->resched = false;
	return 0;
}

void wl_intrson(struct wl_info *wl)
{
	unsigned long flags;

	spin_lock_irqsave(&wl->isr_lock, flags);
	wlc_intrson(wl->wlc);
	spin_unlock_irqrestore(&wl->isr_lock, flags);
}

uint32 wl_intrsoff(struct wl_info *wl)
{
	unsigned long flags;
	uint32 status;

	spin_lock_irqsave(&wl->isr_lock, flags);
	status = wlc_intrsoff(wl->wlc);
	spin_unlock_irqrestore(&wl->isr_lock, flags);
	return status;
}

void wl_intrsrestore(struct wl_info *wl, uint32 macintmask)
{
	unsigned long flags;

	spin_lock_irqsave(&wl->isr_lock, flags);
	wlc_intrsrestore(wl->wlc, macintmask);
	spin_unlock_irqrestore(&wl->isr_lock, flags);
}

int wl_up(struct wl_info *wl)
{
	struct wl_if *wlif;
	int err;

	if (WLPUB_UP(wl->pub))
		return 0;

	err = wlc_up(wl->wlc);
	if (err)
		return err;

	for (wlif = wl->iflist; wlif; wlif = wlif->next)
		if (wlif->registered)
			netif_tx_wake_all_queues(wlif->dev);
	return 0;
}

void wl_down(struct wl_info *wl)
{
	struct wl_if *wlif;

	for (wlif = wl->iflist; wlif; wlif = wlif->next)
		if (wlif->registered)
			netif_tx_stop_all_queues(wlif->dev);

	/*
	 * Chamado com WL_LOCK (BH desligado): tasklet_kill() nao pode ser
	 * usado aqui.  O DPC que vier depois ve pub->up == 0 e sai; quem
	 * desliga de vez (wl_close/remove) mata o tasklet fora do lock.
	 */
	wlc_down(wl->wlc);
}

/*
 * wlc_event_t (wlc_event.h; conferido no wl_event do wl_linux.o do DD-WRT):
 * wl_event_msg_t em ordem do host nos primeiros 48 bytes, depois os
 * ponteiros addr (+48) e data (+56).
 */
#define WLEV_FLAGS(e)		(*(u16 *)((u8 *)(e) + 2))
#define WLEV_TYPE(e)		(*(u32 *)((u8 *)(e) + 4))
#define WLEV_STATUS(e)		(*(u32 *)((u8 *)(e) + 8))
#define WLEV_REASON(e)		(*(u32 *)((u8 *)(e) + 12))
#define WLEV_DATALEN(e)		(*(u32 *)((u8 *)(e) + 20))
#define WLEV_ADDR(e)		((u8 *)(e) + 24)
#define WLEV_BSSCFGIDX(e)	(*((u8 *)(e) + 47))
#define WLEV_DATA(e)		(*(void **)((u8 *)(e) + 56))

static struct wl_if *wl_find_if(struct wl_info *wl, char *ifname, int bssidx)
{
	struct wl_if *wlif;

	for (wlif = wl->iflist; wlif; wlif = wlif->next)
		if (!wlif->dead && wlif->unit == bssidx)
			return wlif;
	for (wlif = wl->iflist; wlif && ifname; wlif = wlif->next)
		if (!wlif->dead && !strcmp(wlif->name, ifname))
			return wlif;
	return NULL;
}

void wl_event(struct wl_info *wl, char *ifname, wlc_event_t *e)
{
	struct wl_cfg_event ev;

	if (!wl->cfg)
		return;
	ev.type = WLEV_TYPE(e);
	ev.status = WLEV_STATUS(e);
	ev.reason = WLEV_REASON(e);
	ev.flags = WLEV_FLAGS(e);
	ev.addr = WLEV_ADDR(e);
	ev.data = WLEV_DATA(e);
	ev.datalen = WLEV_DATALEN(e);
	ev.bsscfgidx = WLEV_BSSCFGIDX(e);
	wl_cfg_event(wl->cfg, wl_find_if(wl, ifname, ev.bsscfgidx), &ev);
}

void wl_event_sync(struct wl_info *wl, char *ifname, wlc_event_t *e)
{
}

void wl_dump_ver(struct wl_info *wl, struct bcmstrbuf *b)
{
	bcm_bprintf(b, "wl%d: r7000-wl version %s\n", WLPUB_UNIT(wl->pub),
		WL_VERSION_STR);
}

void wl_txflowcontrol(struct wl_info *wl, struct wl_if *wlif, bool state,
	int prio)
{
	struct net_device *dev = wlif ? wlif->dev : wl->dev;

	if (wlif && (!wlif->registered || !dev))
		return;
	if (state)
		netif_tx_stop_all_queues(dev);
	else
		netif_tx_wake_all_queues(dev);
}

bool wl_alloc_dma_resources(struct wl_info *wl, uint dmaddrwidth)
{
	/* igual ao original: nada a fazer, a mascara e acertada no probe */
	return TRUE;
}

void *wl_get_wireless_stats(void *dev)
{
	return NULL;
}

int wl_osl_pcie_rc(struct wl_info *wl, uint op, int param)
{
	/* TODO: operacoes no root complex (PERST etc.) usadas por WARs */
	pr_debug("wl%d: wl_osl_pcie_rc(op=%u, param=%d) ignorado\n",
		wl->unit, op, param);
	return 0;
}

void wl_monitor(struct wl_info *wl, wl_rxsts_t *rxsts, void *p)
{
	PKTFREE(wl->osh, p, FALSE);
}

void wl_set_monitor(struct wl_info *wl, int val)
{
}

void *wl_get_ifctx(struct wl_info *wl, int ctx_id, struct wl_if *wlif)
{
	if (ctx_id != IFCTX_NETDEV)
		return NULL;
	return (wlif && wlif->dev) ? wlif->dev : wl->dev;
}

/* nome estavel (o OpenWrt renomeia as netdevs no modo cfg80211) */
char *wl_ifname(struct wl_info *wl, struct wl_if *wlif)
{
	if (wlif)
		return wlif->name;
	return wl->primary ? wl->primary->name : wl->dev->name;
}

/* ---------------- timers ---------------- */

static void wl_timer_cb(struct timer_list *t)
{
	struct wl_timer *wt = from_timer(wt, t, timer);
	struct wl_info *wl = wt->wl;

	WL_LOCK(wl);
	if (wt->set) {
		if (wt->periodic)
			mod_timer(&wt->timer, jiffies + msecs_to_jiffies(wt->ms));
		else
			wt->set = false;
		wt->fn(wt->arg);
	}
	WL_UNLOCK(wl);
}

struct wl_timer *wl_init_timer(struct wl_info *wl, void (*fn)(void *arg),
	void *arg, const char *name)
{
	struct wl_timer *wt;

	wt = kzalloc(sizeof(*wt), GFP_ATOMIC);
	if (!wt)
		return NULL;

	timer_setup(&wt->timer, wl_timer_cb, 0);
	wt->wl = wl;
	wt->fn = fn;
	wt->arg = arg;
	wt->name = name;
	wt->next = wl->timers;
	wl->timers = wt;
	return wt;
}

void wl_add_timer(struct wl_info *wl, struct wl_timer *wt, uint ms, int periodic)
{
	wt->ms = ms;
	wt->periodic = periodic;
	wt->set = true;
	mod_timer(&wt->timer, jiffies + msecs_to_jiffies(ms));
}

bool wl_del_timer(struct wl_info *wl, struct wl_timer *wt)
{
	if (wt->set) {
		wt->set = false;
		/* chamado com WL_LOCK: nao pode esperar o callback */
		if (!timer_delete(&wt->timer))
			return FALSE;
	}
	return TRUE;
}

void wl_free_timer(struct wl_info *wl, struct wl_timer *wt)
{
	struct wl_timer **pp;

	for (pp = &wl->timers; *pp; pp = &(*pp)->next) {
		if (*pp == wt) {
			*pp = wt->next;
			break;
		}
	}
	timer_delete_sync(&wt->timer);
	kfree(wt);
}

/* ---------------- rx / tx ---------------- */

/*
 * Com PKTC o nucleo entrega cadeias (numpkt > 1) ligadas por PKTCLINK
 * no pktc_cb: cada elo e desligado e entregue a pilha separadamente.
 */
void wl_sendup(struct wl_info *wl, struct wl_if *wlif, void *p, int numpkt)
{
	struct net_device *dev = wlif ? wlif->dev : wl->dev;
	wl_native_skb *skb;
	void *next;

	for (; p; p = next) {
		next = PKTCLINK(p);
		PKTSETCLINK(p, NULL);

		if (wlif && (!wlif->registered || wlif->dead)) {
			PKTFREE(wl->osh, p, FALSE);
			continue;
		}

		skb = wlp_to_native(PKTTONATIVE(wl->osh, p));
		if (!skb)
			continue;
		skb->dev = dev;
		skb->protocol = eth_type_trans(skb, dev);
		dev->stats.rx_packets++;
		dev->stats.rx_bytes += skb->len;
		netif_rx(skb);
	}
}

static netdev_tx_t wl_start_xmit(wl_native_skb *skb, struct net_device *dev)
{
	struct wl_if *wlif = dev_wlif(dev);
	struct wl_info *wl = wlif->wl;
	unsigned int len = skb->len;
	struct wl_pkt *wp;
	void *pkt;

	/* imitacao do pacote; em falha o skb ja foi liberado */
	wp = wlp_from_native(skb);
	if (!wp) {
		dev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	WL_LOCK(wl);
	if (wlif->dead) {
		WL_UNLOCK(wl);
		wlp_free(wp);
		dev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	pkt = PKTFRMNATIVE(wl->osh, wp);
	if (!pkt) {
		WL_UNLOCK(wl);
		wlp_free(wp);
		dev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	pktsetprio(pkt, FALSE);
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += len;
	/* o nucleo e dono do pacote a partir daqui, enviado ou nao */
	wlc_sendpkt(wl->wlc, pkt, wlif->wlcif);
	WL_UNLOCK(wl);
	return NETDEV_TX_OK;
}

/* ---------------- isr / dpc ---------------- */

static irqreturn_t wl_isr(int irq, void *dev_id)
{
	struct wl_info *wl = dev_id;
	bool ours, wantdpc = FALSE;

	spin_lock(&wl->isr_lock);
	ours = wlc_isr(wl->wlc, &wantdpc);
	if (ours && wantdpc)
		tasklet_schedule(&wl->dpc_tasklet);
	spin_unlock(&wl->isr_lock);

	return IRQ_RETVAL(ours);
}

static void wl_dpc(struct tasklet_struct *t)
{
	struct wl_info *wl = from_tasklet(wl, t, dpc_tasklet);
	unsigned long flags;

	WL_LOCK(wl);
	if (!WLPUB_UP(wl->pub))
		goto done;

	if (wl->resched) {
		spin_lock_irqsave(&wl->isr_lock, flags);
		wlc_intrsupd(wl->wlc);
		spin_unlock_irqrestore(&wl->isr_lock, flags);
	}

	wl->dpc_info = 0;
	wl->resched = wlc_dpc(wl->wlc, TRUE, &wl->dpc_info);

	if (!WLPUB_UP(wl->pub))
		goto done;

	if (wl->resched) {
		tasklet_schedule(&wl->dpc_tasklet);
	} else {
		spin_lock_irqsave(&wl->isr_lock, flags);
		wlc_intrson(wl->wlc);
		spin_unlock_irqrestore(&wl->isr_lock, flags);
	}
done:
	WL_UNLOCK(wl);
}

/* ---------------- net_device ---------------- */

static int wl_open(struct net_device *dev)
{
	struct wl_info *wl = dev_wlif(dev)->wl;
	int err;

	WL_LOCK(wl);
	err = wl_up(wl);
	if (!err)
		wlc_set(wl->wlc, WLC_SET_PROMISC_ABI, !!(dev->flags & IFF_PROMISC));
	WL_UNLOCK(wl);

	return err ? -ENODEV : 0;
}

static int wl_close(struct net_device *dev)
{
	struct wl_if *wlif = dev_wlif(dev);
	struct wl_if *o;
	struct wl_info *wl = wlif->wl;

	wl_cfg_netdev_stop(wl->cfg, dev);

	WL_LOCK(wl);
	/*
	 * A ultima interface no ar derruba o radio, seja qual for.  Com AP +
	 * cliente a primaria e o cliente, e o supplicant a derruba com o AP
	 * secundario ainda transmitindo: o chip desligado com trafego travava
	 * o SoC (sem oops; o watchdog reiniciava).
	 */
	for (o = wl->iflist; o; o = o->next)
		if (o != wlif && !o->dead && o->dev && netif_running(o->dev))
			break;
	if (o) {
		WL_UNLOCK(wl);
		return 0;
	}
	wl_down(wl);
	WL_UNLOCK(wl);
	tasklet_kill(&wl->dpc_tasklet);
	return 0;
}

static int wl_set_mac_address(struct net_device *dev, void *addr)
{
	struct wl_if *wlif = dev_wlif(dev);
	struct wl_info *wl = wlif->wl;
	struct sockaddr *sa = addr;
	int err;

	if (!is_valid_ether_addr(sa->sa_data))
		return -EADDRNOTAVAIL;

	WL_LOCK(wl);
	err = wlc_iovar_op(wl->wlc, "cur_etheraddr", NULL, 0, sa->sa_data,
		ETH_ALEN, TRUE, wlif->wlcif);
	WL_UNLOCK(wl);
	if (err && wl->cfg)
		err = wl_cfg_set_mac(wl->cfg, wlif, sa->sa_data);
	if (err)
		return -EINVAL;

	eth_hw_addr_set(dev, sa->sa_data);
	return 0;
}

static void wl_set_rx_mode(struct net_device *dev)
{
	struct wl_if *wlif = dev_wlif(dev);
	struct wl_info *wl = wlif->wl;

	/* TODO: mcast_list; por ora aceita todo multicast */
	WL_LOCK(wl);
	if (WLPUB_UP(wl->pub)) {
		wlc_iovar_setint(wl->wlc, "allmulti", 1);
		wlc_set(wl->wlc, WLC_SET_PROMISC_ABI, !!(dev->flags & IFF_PROMISC));
	}
	WL_UNLOCK(wl);
}

/*
 * SIOCDEVPRIVATE: interface do utilitario `wl` (wl_ioctl_t), como no
 * wl_ioctl() original: buffer de pelo menos WLC_IOCTL_MAXLEN (o nucleo
 * pode escrever alem de len), erro BCME_* guardado em pub->bcmerror e
 * convertido por osl_error().
 */
static int wl_siocdevprivate(struct net_device *dev, struct ifreq *ifr,
	void __user *data, int cmd)
{
	struct wl_if *wlif = dev_wlif(dev);
	struct wl_info *wl = wlif->wl;
	wl_ioctl_t ioc;
	void *buf = NULL;
	size_t alloc = 0;
	int bcmerr;

	if (cmd != SIOCDEVPRIVATE)
		return -EOPNOTSUPP;
	if (!capable(CAP_NET_ADMIN))
		return -EPERM;
	if (copy_from_user(&ioc, data, sizeof(ioc)))
		return -EFAULT;

	if (ioc.buf) {
		alloc = max_t(size_t, ioc.len, WLC_IOCTL_MAXLEN_ABI);
		buf = kzalloc(alloc, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
		if (copy_from_user(buf, (void __user *)ioc.buf, ioc.len)) {
			kfree(buf);
			return -EFAULT;
		}
	}

	mutex_lock(&wl->perimeter);
	WL_LOCK(wl);
	bcmerr = wlc_ioctl(wl->wlc, ioc.cmd, buf, ioc.len, wlif->wlcif);
	WL_UNLOCK(wl);
	mutex_unlock(&wl->perimeter);

	if (buf) {
		if (copy_to_user((void __user *)ioc.buf, buf, ioc.len) && !bcmerr)
			bcmerr = BCME_BADADDR;
		kfree(buf);
	}

	if (bcmerr)
		WLPUB_BCMERROR(wl->pub) = bcmerr;
	return osl_error(bcmerr);
}

static const struct net_device_ops wl_netdev_ops = {
	.ndo_open		= wl_open,
	.ndo_stop		= wl_close,
	.ndo_start_xmit		= wl_start_xmit,
	.ndo_set_mac_address	= wl_set_mac_address,
	.ndo_set_rx_mode	= wl_set_rx_mode,
	.ndo_siocdevprivate	= wl_siocdevprivate,
};

/* o utilitario `wl` reconhece a interface pelo driver "wl" no ethtool */
static void wl_get_drvinfo(struct net_device *dev, struct ethtool_drvinfo *info)
{
	strscpy(info->driver, WL_DRV_NAME, sizeof(info->driver));
	strscpy(info->version, WL_VERSION_STR, sizeof(info->version));
}

static const struct ethtool_ops wl_ethtool_ops = {
	.get_drvinfo	= wl_get_drvinfo,
};

static struct wl_if *wl_alloc_if(struct wl_info *wl, struct wlc_if *wlcif,
	uint unit, const char *fmt)
{
	struct net_device *dev;
	struct wl_if *wlif;

	dev = alloc_etherdev(sizeof(struct wl_netpriv));
	if (!dev)
		return NULL;

	wlif = kzalloc(sizeof(*wlif), GFP_ATOMIC);
	if (!wlif) {
		free_netdev(dev);
		return NULL;
	}

	wlif->wl = wl;
	wlif->wlcif = wlcif;
	wlif->dev = dev;
	wlif->unit = unit;
	((struct wl_netpriv *)netdev_priv(dev))->wlif = wlif;

	dev->netdev_ops = &wl_netdev_ops;
	dev->ethtool_ops = &wl_ethtool_ops;
	SET_NETDEV_DEV(dev, &wl->pdev->dev);
	eth_hw_addr_set(dev, WLPUB_CUR_ETHERADDR(wl->pub));
	snprintf(dev->name, IFNAMSIZ, fmt, wl->unit, unit);
	strscpy(wlif->name, dev->name, sizeof(wlif->name));

	wlif->next = wl->iflist;
	wl->iflist = wlif;
	return wlif;
}

static void wl_unlink_if(struct wl_info *wl, struct wl_if *wlif)
{
	struct wl_if **pp;

	for (pp = &wl->iflist; *pp; pp = &(*pp)->next) {
		if (*pp == wlif) {
			*pp = wlif->next;
			return;
		}
	}
}

/*
 * interfaces virtuais (BSS extra, WDS): registro e remocao fora do WL_LOCK
 * (register/unregister dormem), num work so por interface.  Sem
 * cancel_work_sync (simbolo GPL): o wl_del_if so agenda se o work nao
 * estiver ativo, e o work confere o "dead" de novo antes de terminar.
 */
static void wl_reg_work(struct work_struct *work)
{
	struct wl_if *wlif = container_of(work, struct wl_if, reg_work);
	struct wl_info *wl = wlif->wl;
	bool dead;

	WL_LOCK(wl);
	dead = wlif->dead;
	WL_UNLOCK(wl);

	if (!dead && !wlif->registered) {
		if (register_netdev(wlif->dev) == 0)
			wlif->registered = true;
		else
			pr_err("%s: register_netdev falhou\n", wlif->name);
		WL_LOCK(wl);
		dead = wlif->dead;
		if (!dead)
			wlif->work_active = false;
		WL_UNLOCK(wl);
	}
	if (!dead)
		return;

	/* ja fora da iflist: ninguem mais referencia a interface */
	if (wlif->registered)
		unregister_netdev(wlif->dev);
	free_netdev(wlif->dev);
	kfree(wlif);
}

/* chamado com WL_LOCK */
struct wl_if *wl_add_if(struct wl_info *wl, struct wlc_if *wlcif, uint unit,
	struct ether_addr *remote)
{
	struct wl_if *wlif;

	wlif = wl_alloc_if(wl, wlcif, unit, remote ? "wds%d.%d" : "wl%d.%d");
	if (!wlif)
		return NULL;
	INIT_WORK(&wlif->reg_work, wl_reg_work);
	if (wl->cfg_newname && !remote) {
		/* criado pelo wl_cfg_vif_create: quem registra e o cfg80211 */
		strscpy(wlif->dev->name, wl->cfg_newname, IFNAMSIZ);
		wlif->cfg_owned = true;
		wl->cfg_newif = wlif;
		return wlif;
	}
	wlif->work_active = true;
	schedule_work(&wlif->reg_work);
	return wlif;
}

/*
 * chamado com WL_LOCK (bss -C n down, fim do WDS): o xmit passa a descartar
 * e a netdev sai no work
 */
void wl_del_if(struct wl_info *wl, struct wl_if *wlif)
{
	wl_unlink_if(wl, wlif);
	wlif->dead = true;
	wlif->wlcif = NULL;
	if (wlif->cfg_owned) {
		/*
		 * netdev do cfg80211: sai pelo del_virtual_intf; aqui so o
		 * xmit/rx param.  A wl_if fica orfa (vazamento pequeno e raro:
		 * o nucleo nao libera bsscfg no uso normal).
		 */
		wlif->registered = false;
		return;
	}
	if (!wlif->work_active) {
		wlif->work_active = true;
		schedule_work(&wlif->reg_work);
	}
}

/* ---------------- fronteira com o cfg80211 (wl_cfg.h) ---------------- */

/*
 * ioctl do nucleo a partir do cfg80211 (contexto de processo): mesmo
 * protocolo do SIOCDEVPRIVATE, com buffer de WLC_IOCTL_MAXLEN porque o
 * nucleo pode escrever alem de len.
 */
static int wl_cfg_do_ioctl(struct wl_info *wl, struct wlc_if *wlcif, int cmd,
	void *buf, int len)
{
	size_t alloc = max_t(size_t, len, WLC_IOCTL_MAXLEN_ABI);
	void *b = kzalloc(alloc, GFP_KERNEL);
	int bcmerr;

	if (!b)
		return -ENOMEM;
	if (buf && len)
		memcpy(b, buf, len);
	mutex_lock(&wl->perimeter);
	WL_LOCK(wl);
	bcmerr = wlc_ioctl(wl->wlc, cmd, b, len, wlcif);
	WL_UNLOCK(wl);
	mutex_unlock(&wl->perimeter);
	if (buf && len)
		memcpy(buf, b, len);
	kfree(b);
	if (bcmerr)
		WLPUB_BCMERROR(wl->pub) = bcmerr;
	return osl_error(bcmerr);
}

int wl_cfg_locked(struct wl_info *wl, int (*fn)(void *arg), void *arg)
{
	int ret;

	mutex_lock(&wl->perimeter);
	WL_LOCK(wl);
	ret = fn(arg);
	WL_UNLOCK(wl);
	mutex_unlock(&wl->perimeter);
	return ret;
}

void *wl_cfg_bsscfg(struct wl_if *wlif)
{
	return wlc_bsscfg_find_by_wlcif(wlif->wl->wlc, wlif->wlcif);
}

int wl_cfg_ioctl(struct wl_if *wlif, int cmd, void *buf, int len)
{
	return wl_cfg_do_ioctl(wlif->wl, wlif->wlcif, cmd, buf, len);
}

int wl_cfg_ioctl_int(struct wl_if *wlif, int cmd, int val)
{
	return wl_cfg_ioctl(wlif, cmd, &val, sizeof(val));
}

/* "nome\0" + dado; no get o resultado volta no inicio do buffer */
int wl_cfg_iovar(struct wl_if *wlif, const char *name, void *buf, int len,
	bool set)
{
	int nlen = strlen(name) + 1, tot = nlen + len, err;
	u8 *b;

	if (!set)
		tot = max(tot, len);
	b = kzalloc(tot, GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	memcpy(b, name, nlen);
	if (buf && len)
		memcpy(b + nlen, buf, len);
	err = wl_cfg_ioctl(wlif, set ? WLC_SET_VAR : WLC_GET_VAR, b, tot);
	if (!err && !set && buf)
		memcpy(buf, b, len);
	kfree(b);
	return err;
}

int wl_cfg_iovar_int(struct wl_if *wlif, const char *name, int val)
{
	return wl_cfg_iovar(wlif, name, &val, sizeof(val), true);
}

/* "bsscfg:nome\0" + int32 indice + dado */
int wl_cfg_bssiovar(struct wl_info *wl, const char *name, int bssidx,
	void *buf, int len, bool set)
{
	char pfx[48];
	int nlen, tot, err;
	s32 idx = bssidx;
	u8 *b;

	nlen = snprintf(pfx, sizeof(pfx), "bsscfg:%s", name) + 1;
	tot = nlen + sizeof(idx) + len;
	b = kzalloc(max(tot, len), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	memcpy(b, pfx, nlen);
	memcpy(b + nlen, &idx, sizeof(idx));
	if (buf && len)
		memcpy(b + nlen + sizeof(idx), buf, len);
	err = wl_cfg_do_ioctl(wl, wl->primary->wlcif,
		set ? WLC_SET_VAR : WLC_GET_VAR, b, max(tot, len));
	if (!err && !set && buf)
		memcpy(buf, b, len);
	kfree(b);
	return err;
}

struct wl_if *wl_cfg_primary(struct wl_info *wl)
{
	return wl->primary;
}

struct net_device *wl_cfg_ifdev(struct wl_if *wlif)
{
	return wlif->dev;
}

int wl_cfg_ifidx(struct wl_if *wlif)
{
	return wlif->unit;
}

const u8 *wl_cfg_hwaddr(struct wl_info *wl)
{
	return WLPUB_CUR_ETHERADDR(wl->pub);
}

struct device *wl_cfg_device(struct wl_info *wl)
{
	return &wl->pdev->dev;
}

static struct wl_if *wl_find_unit(struct wl_info *wl, int unit)
{
	struct wl_if *wlif;

	for (wlif = wl->iflist; wlif; wlif = wlif->next)
		if (!wlif->dead && wlif->unit == unit)
			return wlif;
	return NULL;
}

/*
 * BSS extra <bssidx> com o radio em down (o chamador garante): o
 * "bsscfg:ssid" cria o bsscfg e o nucleo chama wl_add_if; se o bsscfg ja
 * existia (o nucleo nao libera), so ganha uma net_device nova.
 */
struct wl_if *wl_cfg_vif_create(struct wl_info *wl, int bssidx,
	const char *name, const u8 *mac)
{
	struct wl_cfg_ssid ssid = { 0 };
	struct net_device *dev;
	struct wl_if *wlif;
	int err;

	wlif = wl_find_unit(wl, bssidx);
	if (!wlif) {
		ssid.len = min_t(size_t, strlen(name), sizeof(ssid.ssid));
		memcpy(ssid.ssid, name, ssid.len);
		wl->cfg_newname = name;
		wl->cfg_newif = NULL;
		err = wl_cfg_bssiovar(wl, "ssid", bssidx, &ssid, sizeof(ssid),
			true);
		wlif = wl->cfg_newif;
		wl->cfg_newname = NULL;
		wl->cfg_newif = NULL;
		if (err || !wlif) {
			pr_err("wl%d: bsscfg %d nao criado (%d)\n", wl->unit,
				bssidx, err);
			return ERR_PTR(err ? err : -EIO);
		}
	} else {
		if (wlif->dev)
			return ERR_PTR(-EBUSY);
		dev = alloc_etherdev(sizeof(struct wl_netpriv));
		if (!dev)
			return ERR_PTR(-ENOMEM);
		((struct wl_netpriv *)netdev_priv(dev))->wlif = wlif;
		dev->netdev_ops = &wl_netdev_ops;
		dev->ethtool_ops = &wl_ethtool_ops;
		strscpy(dev->name, name, IFNAMSIZ);
		WL_LOCK(wl);
		wlif->dev = dev;
		wlif->cfg_owned = true;
		WL_UNLOCK(wl);
	}

	dev = wlif->dev;
	SET_NETDEV_DEV(dev, &wl->pdev->dev);
	eth_hw_addr_set(dev, mac);
	err = wl_cfg_bssiovar(wl, "cur_etheraddr", bssidx, (void *)mac,
		ETH_ALEN, true);
	if (err)
		pr_warn("wl%d: MAC do bsscfg %d recusado (%d)\n", wl->unit,
			bssidx, err);
	return wlif;
}

/* a net_device vai embora pelo cfg80211 (needs_free_netdev) */
void wl_cfg_vif_release(struct wl_if *wlif)
{
	struct wl_info *wl = wlif->wl;

	WL_LOCK(wl);
	wlif->registered = false;
	wlif->dev = NULL;
	WL_UNLOCK(wl);
}

struct wl_if *wl_cfg_primary_prepare(struct wl_info *wl, const char *name)
{
	return wl->primary;
}

/*
 * Troca as net_devices de dois wl_if (a primaria e um secundario): o
 * cliente tem de ficar no bsscfg 0 (apsta do nucleo), mas o OpenWrt cria a
 * interface AP antes (e reaproveita a primaria).  Os flags de cada wl_if
 * descrevem o papel do bsscfg e ficam; a primaria do driver passa a ser a
 * net_device que agora esta no bsscfg 0.
 */
void wl_cfg_swap_dev(struct wl_if *a, struct wl_if *b)
{
	struct wl_info *wl = a->wl;
	struct net_device *d;

	WL_LOCK(wl);
	d = a->dev;
	a->dev = b->dev;
	b->dev = d;
	((struct wl_netpriv *)netdev_priv(a->dev))->wlif = a;
	((struct wl_netpriv *)netdev_priv(b->dev))->wlif = b;
	a->registered = b->registered = true;
	wl->dev = wl->primary->dev;
	WL_UNLOCK(wl);
}

void wl_cfg_netdev_registered(struct wl_if *wlif, bool registered)
{
	struct wl_info *wl = wlif->wl;

	WL_LOCK(wl);
	wlif->registered = registered;
	WL_UNLOCK(wl);
}

/* ---------------- probe / remove ---------------- */

static void wl_linux_watchdog(void *ctx)
{
}

static void wl_free(struct wl_info *wl)
{
	struct wl_if *wlif;

	if (wl->irq_ok)
		free_irq(wl->irq, wl);
	tasklet_kill(&wl->dpc_tasklet);

	while ((wlif = wl->iflist)) {
		struct net_device *dev = wlif->dev;

		wl->iflist = wlif->next;
		if (dev && wlif->cfg_owned) {
			/* netdev de BSS extra do cfg80211: o unregister libera */
			if (wlif->registered)
				unregister_netdev(dev);
			else
				free_netdev(dev);
		} else if (dev) {
			if (wlif->registered)
				unregister_netdev(dev);
			if (dev->ieee80211_ptr)
				dev->ieee80211_ptr = NULL;
			free_netdev(dev);
		}
		kfree(wlif);
	}
	wl->dev = NULL;

	/* depois de todas as netdevs: o wiphy nao pode ter interfaces */
	wl_cfg_detach(wl->cfg);
	wl->cfg = NULL;

	if (wl->wlc) {
		wlc_module_unregister(wl->pub, "linux", wl);
		wlc_detach(wl->wlc);
	}
	while (wl->timers)
		wl_free_timer(wl, wl->timers);
	if (wl->regsva)
		iounmap(wl->regsva);
	if (wl->osh)
		osl_detach(wl->osh);
	kfree(wl);
}

static int wl_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct wl_info *wl;
	struct wl_if *wlif;
	uint err = 0;
	u32 val;
	int ret;

	if (!wlc_chipmatch(pdev->vendor, pdev->device))
		return -ENODEV;

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;
	pci_set_master(pdev);

	/* desliga o retry timeout (0x41), como o original */
	pci_read_config_dword(pdev, 0x40, &val);
	if (val & 0x0000ff00)
		pci_write_config_dword(pdev, 0x40, val & 0xffff00ff);

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_disable;

	wl = kzalloc(sizeof(*wl), GFP_KERNEL);
	if (!wl) {
		ret = -ENOMEM;
		goto err_disable;
	}

	dev_info(&pdev->dev, "wl%u: dominio PCI %d, slot %u\n", wl_units,
		pci_domain_nr(pdev->bus), PCI_SLOT(pdev->devfn));

	wl->pdev = pdev;
	wl->unit = wl_units;
	wl->irq = pdev->irq;
	spin_lock_init(&wl->lock);
	spin_lock_init(&wl->isr_lock);
	mutex_init(&wl->perimeter);
	tasklet_setup(&wl->dpc_tasklet, wl_dpc);

	wl->osh = osl_attach(pdev, PCI_BUS, TRUE);
	if (!wl->osh) {
		ret = -ENOMEM;
		goto err_free;
	}

	wl->regsva = ioremap(pci_resource_start(pdev, 0), WL_IO_REGSIZE);
	if (!wl->regsva) {
		ret = -ENOMEM;
		goto err_free;
	}

	wl->wlc = wlc_attach(wl, pdev->vendor, pdev->device, wl->unit, FALSE,
		wl->osh, (void __force *)wl->regsva, PCI_BUS, pdev, NULL, &err);
	if (!wl->wlc) {
		dev_err(&pdev->dev, "wl%d: wlc_attach falhou (err %u)\n",
			wl->unit, err);
		ret = -ENODEV;
		goto err_free;
	}
	wl->pub = wlc_pub(wl->wlc);

	wlif = wl_alloc_if(wl, wlc_wlcif_get_by_index(wl->wlc, 0), 0, "wl%d");
	if (!wlif) {
		ret = -ENOMEM;
		goto err_free;
	}
	/* wl_alloc_if usou "wl%d" com unit do radio */
	wl->dev = wlif->dev;
	wl->primary = wlif;

	wlc_module_register(wl->pub, NULL, "linux", wl, NULL,
		wl_linux_watchdog, NULL, NULL);

	ret = request_irq(wl->irq, wl_isr, IRQF_SHARED, wlif->name, wl);
	if (ret) {
		dev_err(&pdev->dev, "wl%d: request_irq(%d) falhou\n",
			wl->unit, wl->irq);
		goto err_free;
	}
	wl->irq_ok = true;

	/* o wiphy vem antes da netdev (ela ja nasce com ieee80211_ptr) */
	if (wl_cfg80211_mode) {
		ret = wl_cfg_attach(wl, &wl->cfg);
		if (ret) {
			dev_warn(&pdev->dev, "wl%d: cfg80211 falhou (%d), modo wl/nas\n",
				wl->unit, ret);
			wl->cfg = NULL;
		}
	}

	ret = register_netdev(wl->dev);
	if (ret)
		goto err_free;
	wlif->registered = true;

	pci_set_drvdata(pdev, wl);
	if (!wl_dma_dev)
		wl_dma_dev = &pdev->dev;
	wl_units++;

	netdev_info(wl->dev, "Broadcom BCM%04x 802.11 Wireless Controller %s\n",
		pdev->device, WL_VERSION_STR);
	return 0;

err_free:
	wl_free(wl);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void wl_pci_remove(struct pci_dev *pdev)
{
	struct wl_info *wl = pci_get_drvdata(pdev);

	if (!wl)
		return;

	WL_LOCK(wl);
	if (WLPUB_UP(wl->pub))
		wl_down(wl);
	WL_UNLOCK(wl);

	wl_free(wl);
	pci_set_drvdata(pdev, NULL);
	pci_disable_device(pdev);
}

static const struct pci_device_id wl_id_table[] = {
	{ PCI_DEVICE(0x14e4, 0x43a0) },	/* BCM4360 */
	{ PCI_DEVICE(0x14e4, 0x43a1) },
	{ PCI_DEVICE(0x14e4, 0x43a2) },
	{ PCI_DEVICE(0x14e4, 0x4360) },
	{ }
};
MODULE_DEVICE_TABLE(pci, wl_id_table);

static struct pci_driver wl_pci_driver = {
	.name		= WL_DRV_NAME,
	.id_table	= wl_id_table,
	.probe		= wl_pci_probe,
	.remove		= wl_pci_remove,
};

static int __init wl_module_init(void)
{
	int err = wlp_init();

	if (err)
		return err;
	err = pci_register_driver(&wl_pci_driver);
	if (err)
		wlp_exit();
	return err;
}

static void __exit wl_module_exit(void)
{
	pci_unregister_driver(&wl_pci_driver);
	wl_nvram_free();
	wlp_exit();
}

module_init(wl_module_init);
module_exit(wl_module_exit);

MODULE_DESCRIPTION("Broadcom wl (nucleo 7.14) para OpenWrt/R7000");
MODULE_LICENSE("Proprietary");
