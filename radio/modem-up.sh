#!/vendor/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Starts the modem in three steps. radio-bronco.rc runs them in this order:
#   prepare  collect the modem's settings partitions for rmtfs, tell init where persist is
#   files    copy this phone's signed modem files out of persist, once
#   start    start the modem when both of its servers run
PATH=/vendor/bin
DATA=/data/vendor/tmp/tqftpserv	# files the modem reads and writes, served by tqftpserv
PERSIST=/mnt/vendor/persist-ro
SETTINGS=/mnt/vendor/rmtfs	# what rmtfs serves, by its own file names
FSG=/vendor/fsg
umask 077

log() { echo "bronco-modem: $*" > /dev/kmsg; }
die() { log "$*"; exit 1; }
part() { readlink -f "/dev/block/platform/soc@0/1d84000.ufshc/by-name/$1"; }

case $1 in
prepare)
	persist=$(part persist)
	[ -b "$persist" ] && [ "$(blockdev --getro "$persist")" = 1 ] ||
		die "persist is not write protected"

	# The modem keeps its settings twice (fs1, fs2), and a marker in fsc.
	ln -s "$(part modemst1)" $SETTINGS/modem_fs1
	ln -s "$(part modemst2)" $SETTINGS/modem_fs2
	ln -s "$(part fsc)" $SETTINGS/modem_fsc

	# The factory settings (fsg) hold one signed file for each board revision and region.
	# The modem reads them when it has to build its settings again. dsds: two SIM slots.
	name=$(getprop ro.boot.device)$(getprop ro.boot.revision)_dsds_$(getprop ro.boot.radio | tr A-Z a-z)
	gzip -dc "$FSG/$name.img.gz" > $SETTINGS/modem_fsg || {
		rm -f $SETTINGS/modem_fsg
		log "no factory settings for $name"
	}

	i=0
	until [ -e /sys/bus/platform/drivers/ipa/3f40000.ipa ]; do
		i=$((i + 1)); [ $i -lt 10 ] || die "the data path driver (ipa) did not start"
		sleep 0.5
	done
	setprop vendor.bronco.persist "$persist"
	setprop vendor.bronco.modem prepared ;;
files)
	# Only on the first start: afterwards the modem keeps its own copies up to date.
	if [ ! -s $DATA/dhob.bin ] || [ ! -s $DATA/shob.bin ]; then
		cp -r $PERSIST/rfs/msm/mpss/. $DATA/
		[ -s $DATA/dhob.bin ] && [ -s $DATA/shob.bin ] || die "no modem files in persist"
	fi
	setprop vendor.bronco.modem files ;;
start)
	modem=
	for r in /sys/class/remoteproc/*; do [ "$(cat $r/name)" = modem ] && modem=$r; done
	[ -n "$modem" ] || die "no modem"
	[ "$(cat $modem/state)" = offline ] || die "modem is $(cat $modem/state)"
	sleep 1
	for s in rmtfs tqftpserv; do
		[ "$(getprop init.svc.vendor.$s)" = running ] || die "$s is not running"
	done
	echo start > $modem/state || die "start failed"
	log "modem $(cat $modem/state)"
	setprop vendor.bronco.modem ready ;;
esac
