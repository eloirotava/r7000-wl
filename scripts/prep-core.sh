#!/bin/sh
# Junta os objetos binarios do nucleo do wl num unico wl_core.o,
# renomeando os simbolos do kernel 4.4 que mudaram no 6.12 e as funcoes
# de pacote que o nucleo chama direto (skb_push/skb_pull -> wlp_*, que
# operam na imitacao struct wl_pkt: ver package/kernel/wl-r7000/src/wl_pkt.h).
# Uso: prep-core.sh <arvore brcm/arm> <saida wl_core.o>
set -e
brcm=$1; out=$2
: "${CROSS_COMPILE:=arm-linux-gnueabi-}"

# fora do link, como no wl.ko do DD-WRT (puxam simbolos inexistentes)
skip='wl_linux.o wl_iw.o wlc_modesw.o wlc_wmf.o'

objs=""
for o in "$brcm"/wl/sys/*.o "$brcm"/wl/phy/*.o \
	"$brcm"/wl/clm/src/*.o "$brcm"/wl/olpc/src/*.o "$brcm"/wl/ppr/src/*.o \
	"$brcm"/bcmcrypto/*.o \
	"$brcm"/shared/qmath.o "$brcm"/shared/bcm_mpool.o \
	"$brcm"/shared/bcm_notif.o "$brcm"/shared/bcmwpa.o; do
	case " $skip " in *" $(basename "$o") "*) continue ;; esac
	objs="$objs $o"
done

tmp=$(mktemp -d)

# ganchos do SAE/WPA3 (package/kernel/wl-r7000/src/wl_wpa3.c): so as
# chamadas deste objeto para o simbolo vao para wlh_<simbolo>; a funcao
# original continua definida e e chamada pelo gancho.  Codigo do nucleo
# intocado.
hooks="wlc.o:wlc_ap_authresp wlc_ap.o:wlc_sendauth
wlc_akm_ie.o:bcmwpa_akm2WPAauth wlc_assoc.o:bcmwpa_akm2WPAauth
wlc_akm_ie.o:wlc_iem_add_build_fn_mft
wlc_akm_ie.o:wlc_iem_add_parse_fn_mft
wlc.o:skb_pull wlc_ampdu_cmn.o:wlc_sendmgmt wlc_ampdu_rx.o:wlc_sendmgmt
wlc_ap.o:wlc_sendmgmt wlc.o:wlc_frameaction_ampdu"
hobjs=""
for o in $objs; do
	b=$(basename "$o")
	syms=""
	for h in $hooks; do
		[ "${h%%:*}" = "$b" ] && syms="$syms ${h#*:}"
	done
	if [ -n "$syms" ]; then
		args=""
		for s in $syms; do
			"${CROSS_COMPILE}nm" "$o" | grep -q " U $s\$" ||
				{ echo "gancho: $b nao chama $s" >&2; exit 1; }
			args="$args --redefine-sym $s=wlh_$s"
		done
		"${CROSS_COMPILE}objcopy" $args "$o" "$tmp/h_$b"
		echo "ganchos em $b:$syms"
		o="$tmp/h_$b"
	fi
	hobjs="$hobjs $o"
done
objs=$hobjs

"${CROSS_COMPILE}ld" -r -o "$tmp/core.o" $objs
"${CROSS_COMPILE}objcopy" \
	--redefine-sym kmalloc_caches=wl_kmalloc_caches \
	--redefine-sym kmem_cache_alloc=wl_kmem_cache_alloc \
	--redefine-sym __kmalloc=wl___kmalloc \
	--redefine-sym skb_push=wlp_push \
	--redefine-sym skb_pull=wlp_pull \
	"$tmp/core.o" "$out"
rm -rf "$tmp"
echo "$(echo $objs | wc -w) objetos -> $out"
"${CROSS_COMPILE}nm" -u "$out" | awk '{print $2}' | sort > "$out.undef"
echo "$(wc -l < "$out.undef") simbolos indefinidos (lista em $out.undef)"
