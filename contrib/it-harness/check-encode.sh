#!/bin/bash
# Checks what the harness's encoder tests wrote, fetched from the guest's Documents:
#   check-encode.sh encode.mov              the generated pictures (harness.c, encode_picture), all 60, in order
#   check-encode.sh export.mov h264.mp4     the movie exported from the app's own, against it: scaled, by time
# Decodes every picture with ffmpeg and compares it with its source. MIN_PSNR is the least any may have: 40 dB for the
# first, which has bits to spare; 20 for the second, small and at a low rate.
set -euo pipefail
[ $# = 1 ] || [ $# = 2 ] || { sed -n '2,6p' "$0" >&2; exit 2; }
probe() { ffprobe -v error -select_streams v -show_entries "$1" -of csv=p=0:s=x "${@:2}" | head -1; }
got=$(probe stream=nb_read_frames -count_frames "$1")
if [ $# = 1 ]; then
    v='mod(X+Y+2*N,256)' bx='mod(6*N,576)' want=60 least=${MIN_PSNR:-40}
    source=(-f lavfi -i "color=s=640x480:r=30:d=2,format=yuv420p,geq=lum='if(between(X-$bx,0,63)*between(Y-208,0,63),if(mod(floor((X-$bx)/8)+floor((Y-208)/8),2),220,30),48+if(lt($v,128),$v,255-$v))':cb='96+floor(X/5)':cr='96+floor(Y*128/480)'")
    # By picture: their times are the container's business.
    a='settb=1/30,setpts=N,' b='settb=1/30,setpts=N,'
else
    source=(-i "$2") least=${MIN_PSNR:-20}
    want=$(awk -v d="$(probe stream=duration "$2")" -v r="$(probe stream=r_frame_rate "$1")" \
        'BEGIN { split(r, f, "/"); printf "%.0f", d * f[1] / f[2] }')
    a='' b="scale=$(probe stream=width,height "$1" | tr x :),"
fi
errors=$(ffmpeg -hide_banner -nostats -loglevel error -i "$1" -an -f null - 2>&1 | head -3)
worst=$(ffmpeg -hide_banner -nostats -i "$1" "${source[@]}" -an \
    -lavfi "[0:v]${a}format=yuv420p[a];[1:v]${b}format=yuv420p[b];[a][b]psnr=shortest=1:repeatlast=0" -f null - 2>&1 |
    sed -n 's/.*PSNR.* min:\([0-9.inf]*\).*/\1/p')
echo "$1: $got of $want pictures, worst PSNR ${worst:-none} dB, $(wc -c < "$1" | tr -d ' ') bytes${errors:+; decoder: $errors}"
[ -z "$errors" ] && [ -n "$worst" ] && [ $((got - want)) -ge -1 ] && [ $((got - want)) -le 1 ] &&
    awk -v w="$worst" -v m="$least" 'BEGIN { exit !(w == "inf" || w + 0 >= m) }'
