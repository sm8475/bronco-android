#!/vendor/bin/sh
# Tell the codec service what the video unit can offer.
PATH=/vendor/bin
state=failed
for name in /sys/devices/platform/soc@0/aa00000.video-codec/video4linux/video*/name; do
	[ -r "$name" ] && read -r device < "$name" || continue
	# Without these the service offers no codec and Android uses the CPU.
	case "$device" in
	qcom-iris-decoder)
		for codec in h264 hevc vp9; do
			setprop ro.vendor.v4l2_codec2.decoder.supported.$codec true
		done
		state=ready ;;
	qcom-iris-encoder)
		for codec in h264 hevc; do
			setprop ro.vendor.v4l2_codec2.encoder.supported.$codec true
		done ;;
	esac
done
[ $state = ready ] || echo "video-modules: no decoder" > /dev/kmsg
setprop vendor.bronco.video $state
[ $state = ready ]
