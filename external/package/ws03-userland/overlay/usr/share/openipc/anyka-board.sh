# Yoton WS03: what OpenIPC's load_anyka (anyka-osdrv-ak3918av130) does not know.
# Sourced by load_anyka; defines board_ak_isp, board_sensor and board_modules.
#
# WS03 units ship with one of two SmartSens sensors at I2C 0x30: the SC4336
# (chip id 0xdc42; ipcinfo says "sc4336", or "sc3b2aq" from some vendor
# tables) or the SC3336 (chip id 0xcc41; ipcinfo says "sc3336"). OpenIPC
# ships no driver for either. This image carries the project's GPL-2.0
# module for each in /lib/modules/<kver>/anyka, next to the package
# modules, and the package's post-build depmod run puts them in modules.dep,
# so modprobe is the one and only load path. Both modules bind the same
# anyka,sensor0 DT node, so exactly one is loaded, chosen from the detected
# sensor name. There is deliberately no hand-staged module fallback: that
# directory was a test staging area no package ever creates.
# With no module for the detected sensor, board_sensor fails and load_anyka
# stops before the video modules, as it does for any unknown sensor.
PKG=/lib/modules/$(uname -r)/anyka

# The sensor name exactly as load_anyka reads it (environment first, then
# ipcinfo, lower case). board_ak_isp runs before load_anyka reads it, and
# its parameters depend on the sensor.
board_sensor_name() {
	s=$(fw_printenv -n sensor 2>/dev/null)
	[ -n "$s" ] || s=$(ipcinfo --short-sensor 2>/dev/null)
	echo "$s" | tr 'A-Z' 'a-z'
}

# Load one module by name through modprobe, which resolves the module's own
# dependencies (sensor_* -> ak_i2c) from modules.dep. Extra arguments are
# passed to the module as parameters.
board_load_file() {
	n=$1
	shift
	grep -q "^$n " /proc/modules && return 0
	modprobe "$n" "$@" || {
		log_vendor "modprobe $n failed"
		return 1
	}
	log_vendor "ws03: loaded $n"
}

# ak_isp 1.0.16 stores the sensor's line count at subdev probe. The SC4336
# module's 2304x1296 output is a crop of a taller array, and the block the
# streamer sends at run time runs 1296 lines, so the frame length monitor is
# off for it (camera-proven order, sensor_s7). The SC3336's native mode is
# 2304x1296, so it keeps ak_isp's default, as the camera-tested SC3336 RAM
# boots did. The factory module keeps its exact old ak_isp line.
board_ak_isp() {
	if [ "$(board_sensor_name)" = sc3336 ] && [ -f "$PKG/sensor_sc3336.ko" ]; then
		load ak_isp
	elif [ -f "$PKG/sensor_sc4336.ko" ]; then
		load ak_isp mipi0_frame_length_monitor=0
	else
		load ak_isp
	fi
}

board_sensor() {
	case "$1" in
		sc4336|sc3b2aq)
			# ipcinfo reports the SC4336 as either name depending on the
			# vendor table it read; both are the same part here.
			[ -f "$PKG/sensor_sc4336.ko" ] || return 1
			board_load_file sensor_sc4336 check_id=1
			;;
		sc3336)
			[ -f "$PKG/sensor_sc3336.ko" ] || return 1
			board_load_file sensor_sc3336 check_id=1
			;;
		*)
			return 1
			;;
	esac
}

# SAR-ADC and PWM character device modules: no open module exists for either,
# so nothing is loaded here. ws03-io reports "no pwmchip"/"no adc" when the
# character devices are absent, which is the shipped behaviour.
board_modules() {
	return 0
}
