#!/bin/sh
# Teste do wl com cfg80211 no R7000, tudo em /tmp (nada na flash).
# Uso (no roteador, com wl.ko/compat.ko/cfg80211.ko em /tmp/wlcfg):
#   sh t-cfg.sh load      -> tira o wl antigo, carrega compat+cfg80211+wl
#   sh t-cfg.sh ap [ch]   -> AP WPA2-PSK no radio de 2.4 com o hostapd do kit
#   sh t-cfg.sh info      -> iw dev / estacoes / dmesg
#   sh t-cfg.sh unload    -> derruba e volta ao wl antigo (cfg80211=0)
D=/tmp/wlcfg
K=/root/b43kit
export LD_LIBRARY_PATH=$K/wpx/r/usr/lib:$K/wpx/r/lib:$K/iwx/r/usr/lib:$K/iwx/r/lib
IW=$K/iwx/r/usr/sbin/iw
HOSTAPD=$K/wpx/r/usr/sbin/hostapd

phy_of_band() {	# 2 | 5
	for p in $(ls /sys/class/ieee80211/ 2>/dev/null); do
		if $IW phy "$p" info | grep -q "5180.0 MHz"; then
			[ "$1" = 5 ] && { echo "$p"; return; }
		else
			[ "$1" = 2 ] && { echo "$p"; return; }
		fi
	done
}

case "$1" in
load)
	wifi down 2>/dev/null; sleep 1
	killall nas hostapd wpad 2>/dev/null
	rmmod wl 2>/dev/null; sleep 1
	for d in /sys/bus/pci/drivers/bcma-pci-bridge/*:*; do
		[ -e "$d" ] && echo "$(basename "$d")" > /sys/bus/pci/drivers/bcma-pci-bridge/unbind
	done
	grep -q '^compat ' /proc/modules || insmod $D/compat.ko || exit 1
	grep -q '^cfg80211 ' /proc/modules || insmod $D/cfg80211.ko || exit 1
	insmod $D/wl.ko || exit 1
	sleep 2
	dmesg | grep -E 'wl[0-9]|cfg80211|wiphy' | tail -12
	$IW dev
	;;
ap)
	ch=${2:-6}
	p=$(phy_of_band 2)
	dev=$(ls /sys/class/ieee80211/$p/device/net/ | head -1)
	echo "phy=$p dev=$dev"
	ip link set "$dev" down
	ip link set "$dev" name wlcfg0
	cat > /tmp/hapd-cfg.conf <<EOF
interface=wlcfg0
bridge=br-lan
driver=nl80211
ssid=wl-cfg-r7000
country_code=BR
hw_mode=g
channel=$ch
ieee80211n=1
wmm_enabled=1
auth_algs=1
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_passphrase=wlcfgteste123
ctrl_interface=/var/run/hostapd
EOF
	start-stop-daemon -S -b -n hostapd-cfg -x $HOSTAPD -- -dd -f /tmp/hapd-cfg.log /tmp/hapd-cfg.conf
	sleep 6
	tail -25 /tmp/hapd-cfg.log
	$IW dev
	;;
info)
	$IW dev
	for d in $(ls /sys/class/net | grep -E '^(wlcfg|phy)'); do
		echo "== $d"; $IW dev "$d" station dump
	done
	dmesg | tail -20
	;;
unload)
	killall hostapd wpad 2>/dev/null; sleep 1
	rmmod wl; rmmod cfg80211; rmmod compat
	insmod wl cfg80211=0 2>/dev/null || insmod wl
	;;
esac
