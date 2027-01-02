#!/vendor/bin/sh
# Wait until all camera drivers have found their parts. ueventd gives the camera service its device nodes.
PATH=/vendor/bin
fail() {
	echo "camera-modules: $1" > /dev/kmsg
	setprop vendor.bronco.camera failed
	exit 1
}
# The subdevices appear when the last sensor has probed.
i=0
until [ -e /dev/v4l-subdev0 ] && [ -e /dev/media0 ]; do
	i=$((i + 1)); [ $i -lt 40 ] || fail "no camera"
	sleep 0.1
done
sleep 0.5
# Our camera service offers all pixels for photos only.
echo 1 > /sys/module/bronco_cam/parameters/full_res || fail "no full resolution"
setprop vendor.bronco.camera ready
