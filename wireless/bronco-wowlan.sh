#!/vendor/bin/sh
# Which Wi-Fi traffic wakes the phone. The chip drops broadcasts in sleep. The rules
# stay until the next start, as wpa_supplicant_overlay.conf keeps others from
# replacing them.
# Patterns, from the Ethernet type on: IPv4, IPv6 with TCP, IPv6 with UDP.
PATH=/vendor/bin
echo 1 > /sys/module/ath11k/parameters/wow_sleep
phy=$(cat /sys/class/net/wlan0/phy80211/name) || exit 1
exec iw phy "$phy" wowlan enable disconnect gtk-rekey-failure patterns \
	12+08:00 12+86:dd:-:-:-:-:-:-:06 12+86:dd:-:-:-:-:-:-:11
