#!/vendor/bin/sh
# Give Wi-Fi and Bluetooth (WCN6855) their addresses.
PATH=/vendor/bin
log() { echo "bronco-radio: $*" > /dev/kmsg; }
valid_mac() { echo "$1" | grep -qE '^[0-9A-Fa-f][02468ACEace](:[0-9A-Fa-f]{2}){5}$'; }

i=0
until [ -e /sys/class/net/wlan0 ] || [ $i -ge 24 ]; do i=$((i + 1)); sleep 0.5; done
# ABL passes the phone's own address, without the androidboot prefix.
mac=$(sed -n 's/.*wifimacaddr=\([0-9A-Fa-f:]*\).*/\1/p' /proc/cmdline)
if [ -e /sys/class/net/wlan0 ]; then
	if valid_mac "$mac"; then ifconfig wlan0 hw ether "$mac" || log "Wi-Fi address not set"; fi
	setprop vendor.bronco.wifi ready
	log "wlan0 is ready"
else
	log "wlan0 did not appear"
fi

# The controller has no address of its own. init passes the one the phone was
# made with, which ABL gives in androidboot.btmacaddr.
addr=$1
valid_mac "$addr" || { log "no Bluetooth address from the bootloader"; exit 1; }
i=0
until timeout 5 /vendor/bin/bt-set-addr 0 "$addr"; do
	i=$((i + 1))
	[ $i -lt 30 ] || { log "Bluetooth address not set"; exit 1; }
	sleep 0.5
done
setprop vendor.bronco.bluetooth ready
log "Bluetooth is ready"
