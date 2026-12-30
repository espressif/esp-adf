#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Start a synthetic LAN stream. The one-second flash and beep share a clock.
set -euo pipefail
ip=${1:?Please specify the LAN IPv4 address of this computer}
[[ $ip =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}$ ]] || exit 2
mode=${2:-dual}
case "$mode" in
    dual) rtsp=(-c:a pcm_alaw -bsf:a pcm_rechunk=n=160 -ar 8000 -ac 1) ;;
    video) rtsp=(-an) ;;
    aac) rtsp=(-c:a aac -ar 16000 -ac 1 -b:a 24k) ;;
    *) echo "Expected dual, video or aac" >&2; exit 2 ;;
esac
rtmp=(-c:a libmp3lame -ar 44100 -ac 1 -b:a 64k)
if [[ $mode == aac ]]; then rtmp=("${rtsp[@]}"); fi
IP=$ip
server=$(command -v "${MEDIAMTX:-mediamtx}")
encoder=$(command -v "${FFMPEG:-ffmpeg}")
tmp=$(mktemp -d)
cleanup() {
    for pid in ${rt:-} ${rm:-} ${sv:-}; do kill "$pid" 2>/dev/null || true; done
    wait || true
    rm -f "$tmp/av.yml"
    rmdir "$tmp"
}
trap cleanup EXIT
trap 'exit 0' TERM INT
cat >"$tmp/av.yml" <<EOF
logLevel: info
hls: false
webrtc: false
srt: false
moq: false
rtspAddress: $IP:18554
rtspTransports: [tcp, udp]
rtpAddress: $IP:18000
rtcpAddress: $IP:18001
rtmpAddress: $IP:11935
authInternalUsers:
  - user: any
    ips: [$IP]
    permissions:
      - action: publish
  - user: any
    ips: []
    permissions:
      - action: read
paths:
  demo/live:
  demo/av:
EOF
"$server" "$tmp/av.yml" &
sv=$!
sleep 1
kill -0 "$sv"
ff=("$encoder" -loglevel error -nostdin -re -f lavfi -i 'testsrc2=size=320x240:rate=10'
    -f lavfi -i 'sine=frequency=660:sample_rate=16000' -t 780 -c:v libx264 -threads 1
    -vf "drawbox=x=8:y=8:w=75:h=50:color=white:t=fill:enable='lt(mod(t,1),0.1)',drawtext=text='%{pts\\:hms}':fontcolor=white:fontsize=18:x=95:y=12:box=1:boxcolor=black"
    -af "volume='if(lt(mod(t,1),0.1),0.35,0)':eval=frame"
    -profile:v baseline -pix_fmt yuv420p -tune zerolatency -g 10 -bf 0 -b:v 105k -maxrate 130k -bufsize 100k)
"${ff[@]}" "${rtsp[@]}" -f rtsp -pkt_size 1000 -rtsp_transport tcp "rtsp://$ip:18554/demo/live" &
rt=$!
"${ff[@]}" "${rtmp[@]}" -f flv "rtmp://$ip:11935/demo/av" &
rm=$!
wait -n
