#!/vendor/bin/sh
# Keeps the phone awake while it is connected to a computer, so that the serial
# consoles and adb stay reachable. Suspending the USB link also wakes the phone
# again right away. Without a computer the phone may sleep.
PATH=/vendor/bin
usb=/sys/class/power_supply/qcom-battmgr-usb/online
udc=/sys/class/udc/a600000.usb/state
pipe=/dev/bronco-usb-awake
[ -p $pipe ] || mkfifo -m 0600 $pipe
exec 3<>$pipe
echo bronco_usb >/sys/power/wake_lock
held=1
while :; do
	on=0
	state=
	read -r on <$usb
	read -r state <$udc
	if [ "$on" = 1 ] && [ "$state" = configured ]; then want=1; else want=0; fi
	if [ $want != $held ]; then
		if [ $want = 1 ]; then f=wake_lock; else f=wake_unlock; fi
		echo bronco_usb >/sys/power/$f && held=$want
	fi
	# Waits without starting a process.
	read -r -t 2 _ <&3
done
