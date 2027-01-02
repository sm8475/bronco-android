#!/vendor/bin/sh
# Load the sound drivers and check the card before the audio service may use it.
# If anything is missing, Android gets an output that plays nothing.
PATH=/vendor/bin
say() { echo "audio-modules: $1" > /dev/kmsg; }
fail() { say "$1, staying silent"; setprop vendor.audio.card failed; exit 1; }
setprop vendor.audio.card loading || exit 1
bus=/sys/bus/platform/devices/3250000.soundwire

modprobe -a -d /vendor/lib/modules pinctrl-sm8450-lpass-lpi soundwire-qcom apr snd-q6apm q6prm \
	q6prm-clocks q6apm-dai q6apm-lpass-dais snd-soc-lpass-rx-macro snd-soc-lpass-tx-macro \
	snd-soc-lpass-va-macro snd-soc-lpass-wsa-macro snd-soc-wsa883x snd-soc-wcd938x-sdw snd-soc-wcd938x \
	snd-soc-sc8280xp || fail "the drivers did not load"

amplifiers() { cat $bus/sdw-master-*/sdw:*/status 2>/dev/null | grep -c '^Attached$'; }
i=0
until [ -e /dev/snd/controlC0 ] && [ -e /dev/snd/pcmC0D0p ] && [ -e /dev/snd/pcmC0D2c ] &&
	[ "$(amplifiers)" = 2 ]; do
	i=$((i + 1))
	if [ "$i" -ge 100 ]; then
		for dev in "$bus"/sdw-master-*/sdw:*; do
			[ -d "$dev" ] || continue
			say "${dev##*/} $(cat "$dev/status")"
		done
		fail "incomplete sound card"
	fi
	sleep 0.1
done
setprop vendor.audio.card present || exit 1
say "card and both amplifiers present"

# USB sound devices, after the phone's own card so that that one stays card 0
modprobe -a -d /vendor/lib/modules snd-usb-audio || say "no USB sound"
