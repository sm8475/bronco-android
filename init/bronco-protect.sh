#!/vendor/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Set the partitions with this phone's own calibration, identity and factory settings
# read-only in the kernel, before anything is mounted. SELinux allows only this script
# to change that setting, and only for these partitions. modemst1, modemst2 and fsc are
# left out: the modem saves its settings there.
PATH=/vendor/bin
[ "$1" = recovery ] && PATH=/system/bin
P=/dev/block/platform/soc@0/1d84000.ufshc/by-name
bad=
for n in persist prodpersist fsg_a fsg_b hw utags utagsBackup cid \
	carrier kpan devinfo secdata secdataBackup; do
	d=$(readlink -f $P/$n)
	blockdev --setro "$d" && [ "$(blockdev --getro "$d")" = 1 ] || bad="$bad $n"
done
if [ -n "$bad" ]; then
	echo "bronco-protect: NOT read-only:$bad" > /dev/kmsg
	exit 1
fi
echo 'bronco-protect: calibration and identity are read-only' > /dev/kmsg
