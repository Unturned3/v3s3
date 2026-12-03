#!/bin/sh
set -eu
set -o pipefail

die() {
	printf '%s\n' "$*" >&2
	exit 1
}

usage() {
	printf '%s\n' "Usage: $0 WIDTH HEIGHT SECONDS OUTPUT" \
		"Supported resolutions: 640 480 and 1920 1080 at 30 fps." >&2
}

find_media() {
	for media in /dev/media*; do
		[ -c "$media" ] || continue
		if device=$(media-ctl -d "$media" -e "$1" 2>/dev/null) && [ -c "$device" ]; then
			printf '%s\n' "$media"
			return 0
		fi
	done
	return 1
}

stream_failed() {
	tail -n 8 "$work/capture.log" >&2
	die "$1"
}

stop_recording() {
	if [ -n "${capture_pid:-}" ]; then
		kill "$capture_pid" 2>/dev/null || :
		wait "$capture_pid" 2>/dev/null || :
	fi
	exit 1
}

if [ "${1:-}" = "--help" ]; then
	usage
	exit 0
fi
[ "$#" -eq 4 ] || { usage; exit 2; }
width=$1
height=$2
fps=30
case "$width $height" in
	'640 480') hblank=2920 vblank=2936 exposure=2700 ;;
	'1920 1080') hblank=1528 vblank=683 exposure=1680 ;;
	*) usage; exit 2 ;;
esac
frames=$(awk -v seconds="$3" -v fps="$fps" '
	BEGIN {
		count = seconds * fps
		if (seconds !~ /^[0-9]+([.][0-9]+)?$/ || count < 0.5 || count > 2147483647)
			exit 1
		printf "%.0f\n", int(count + 0.5)
	}
') || die "Give a positive duration that rounds to at least one frame."

[ -n "$4" ] || die "Give an output path."
case "$4" in
	/*) output=$4 ;;
	*) output=$PWD/$4 ;;
esac
[ ! -e "$output" ] && [ ! -L "$output" ] || die "Output already exists: $output"
directory=${output%/*}
[ -n "$directory" ] || directory=/

for tool in media-ctl v4l2-ctl tau-h264-capture ffmpeg flock; do
	command -v "$tool" >/dev/null || die "Missing $tool."
done
exec 9>/run/tau-record-h264.lock
flock -n 9 || die "Another recording is in progress."
work=$(mktemp -d "$directory/.tau-record.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap stop_recording HUP INT TERM

sensor_id=1-0010
sensor_name="imx219 $sensor_id"
if [ ! -L "/sys/bus/i2c/devices/$sensor_id/driver" ]; then
	printf '%s\n' "$sensor_id" > /sys/bus/i2c/drivers_probe
fi
isp=$(find_media sun6i-isp-capture) || die "ISP capture device unavailable."
cedrus=$(find_media cedrus-enc-source) || die "Cedrus encoder unavailable."
sensor=$(media-ctl -d "$isp" -e "$sensor_name")
[ -c "$sensor" ] || die "IMX219 unavailable after probe."
capture=$(media-ctl -d "$isp" -e sun6i-isp-capture)
encoder=$(media-ctl -d "$cedrus" -e cedrus-enc-source)

media-ctl -d "$isp" -l \
	'"sun6i-csi-bridge":1->"sun6i-csi-capture":0[0],"sun6i-csi-bridge":1->"sun6i-isp-proc":0[1]'
v4l2-ctl -d "$sensor" -c horizontal_flip=0,vertical_flip=0
format="SRGGB10_1X10/${width}x${height}"
media-ctl -d "$isp" -V \
	"\"$sensor_name\":0[fmt:$format field:none],\"sun6i-mipi-csi2\":0[fmt:$format field:none],\"sun6i-csi-bridge\":0[fmt:$format field:none],\"sun6i-isp-proc\":0[fmt:$format field:none]"
v4l2-ctl -d "$sensor" -c "test_pattern=0,horizontal_blanking=$hblank,vertical_blanking=$vblank"
v4l2-ctl -d "$sensor" -c "exposure=${TAU_EXPOSURE:-$exposure},analogue_gain=${TAU_ANALOGUE_GAIN:-180},digital_gain=${TAU_DIGITAL_GAIN:-1536}"

printf 'Recording %s frames at %sx%s and %s fps\n' "$frames" "$width" "$height" "$fps" >&2
for attempt in 1 2 3; do
	tau-h264-capture "$capture" "$encoder" "$width" "$height" "$frames" "$work/clip.h264" \
		2>"$work/capture.log" &
	capture_pid=$!
	status=0
	wait "$capture_pid" || status=$?
	capture_pid=
	[ "$status" -ne 0 ] || break
	# EX_TEMPFAIL reports ENOMEM while setting up the DMA queues.
	if [ "$status" -ne 75 ] || [ "$attempt" -eq 3 ]; then
		stream_failed "Camera capture or encoding failed."
	fi
	cat "$work/capture.log" >&2
	printf '%s\n' "Retrying DMA allocation after closing the queues." >&2
	sleep 1
done
[ -s "$work/clip.h264" ] || stream_failed "Cedrus returned no H.264 frames."
cat "$work/capture.log" >&2

timing="setts=pts=N/($fps*TB):dts=N/($fps*TB):duration=1/($fps*TB)"
ffmpeg -nostdin -loglevel error -xerror \
	-r "$fps" -f h264 -i "$work/clip.h264" -map 0:v:0 -c:v copy \
	-bsf:v "h264_metadata=video_full_range_flag=1:matrix_coefficients=6,$timing" \
	-movflags +faststart "$work/clip.mp4"
rm "$work/clip.h264"
encoded=$(ffmpeg -nostdin -loglevel error -xerror -i "$work/clip.mp4" \
	-map 0:v:0 -c:v copy -f framecrc - |
	awk '/^0,/ { count++ } END { print count + 0 }')
[ "$encoded" -eq "$frames" ] || stream_failed "Expected $frames encoded frames, got $encoded."
tau-h264-capture --release-file-cache "$work/clip.mp4"
mv -nT "$work/clip.mp4" "$output"
[ ! -e "$work/clip.mp4" ] || die "Output already exists: $output"
printf 'Saved %s\n' "$output"
