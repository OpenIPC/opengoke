#!/bin/sh
# Try OpenGoke's modules on a GK7102C-A camera for one boot.
#
#   sh try.sh arm       from the directory with hal.ko, hw_crypto.ko and media.ko;
#                       without media.ko the camera's own is used. Then reboot
#   sh try.sh report    after that reboot
#
# Nothing is flashed. "arm" adds an init script that deletes itself before it
# does anything else, and then only mounts over files: the boot after this one
# has the camera's own modules again, also after a power cut.

GOKE=/lib/modules/$(uname -r)/goke
HOOK=/etc/init.d/S00opengoke
DIR=/etc/opengoke

arm() {
	# the one media.ko whose key's place is known: SDK v2.1.0's
	if [ "$(md5sum < "$GOKE/media.ko")" != "4483d37abd8d80f602af633b298475b8  -" ]; then
		echo "$GOKE/media.ko is not the SDK v2.1.0 one, not trying" >&2
		return 1
	fi
	rm -rf $DIR		# an earlier one can have had a media.ko
	mkdir -p $DIR && cp hal.ko hw_crypto.ko $DIR/ || return 1
	[ ! -e media.ko ] || cp media.ko $DIR/ || return 1
	cat > $DIR/load_goke <<'EOF'
#!/bin/sh
insmod() {
	case "$1" in
	hal.ko) command insmod /tmp/opengoke/hal.ko fw_key="$(dd if=media.ko bs=4 skip=21361 count=2 2>/dev/null | hexdump -v -e '1/1 "%02x"')" ;;
	hw_crypto.ko) command insmod /tmp/opengoke/hw_crypto.ko ;;
	media.ko)
		[ ! -e /tmp/opengoke/media.ko ] || set -- /tmp/opengoke/media.ko
		command insmod "$@"
		;;
	*) command insmod "$@" ;;
	esac
}
. /tmp/opengoke/load_goke.stock
EOF
	cat > $HOOK <<'EOF'
#!/bin/sh
[ "$1" = start ] || exit 0
mkdir /tmp/opengoke && mv /etc/opengoke/* /tmp/opengoke/
rm -rf /etc/opengoke /etc/init.d/S00opengoke
sync
[ ! -e /etc/init.d/S00opengoke ] || exit 1
cd /tmp/opengoke || exit 1
cp /usr/bin/load_goke load_goke.stock && chmod 755 load_goke &&
	mount -o bind load_goke /usr/bin/load_goke
EOF
	chmod 755 $HOOK && sync
	echo "Armed for the next boot only. Reboot now."
}

report() {
	echo "uptime:  $(uptime)"
	echo "hal:     $(dmesg | grep 'hal:' || echo 'nothing from OpenGoke: the stock module, or dmesg has wrapped')"
	echo "media:   $(grep '^media ' /proc/modules)"
	echo "errors:  $(dmesg | grep -E 'allocation failure|BUG|Oops|Unable to handle' || echo none)"
	echo "chip:    $(ipcinfo -c) sensor $(ipcinfo -s)"
	cat /proc/interrupts
	sleep 5
	echo "5 s later:"
	cat /proc/interrupts
	logread | grep majestic | grep -iE 'goke|firmware|error' | tail -n 15
}

case "$1" in
arm | report) "$1" ;;
*) sed -n '2,11s/^# \{0,1\}//p' "$0" ;;
esac
