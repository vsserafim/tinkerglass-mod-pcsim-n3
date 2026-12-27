#!/usr/bin/env bash
# Makes waiting_h264.h again: the waiting screen as a single H.264 IDR frame, which the program gives to the decoder as if
# it came from the PC. It needs ffmpeg with libx264 and drawtext:
#
#   bash waiting.sh <AtkinsonHyperlegible-Bold.ttf>      the font of tinkerglass, in its device/lib/ui/font
#
# The idea and the x264 options are from bridge/gen_waiting.sh of PC Display. SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
t="$(mktemp -d)"; trap 'rm -rf "$t"' EXIT
cp "$1" "$t/f.ttf"; cd "$t"
label() { echo "drawtext=fontfile=f.ttf:text='$1':fontsize=$2:fontcolor=$3:x=(w-text_w)/2:y=$4"; }
ffmpeg -loglevel error -f lavfi -i color=black:s=1920x1080:r=60 -frames:v 1 \
  -vf "$(label 'PC Sim N3' 96 white 380),$(label 'Waiting for the PC' 56 0xC8C8C8 520),$(label 'In Goggles Utils, open VTX and choose Goggles N3' 40 0x909090 620),$(label 'Press Back to exit' 40 0x909090 680)" \
  -c:v libx264 -profile:v high -level 4.2 -pix_fmt yuv420p -preset veryslow -crf 18 \
  -x264-params keyint=1:repeat-headers=1 -bsf:v h264_metadata=aud=insert -f h264 w.h264
{
  echo '/* Made by waiting.sh. Do not edit. */'
  echo 'static const unsigned char waiting_h264[] = {'
  od -An -v -tu1 -w32 w.h264 | sed -E 's/ +/,/g; s/^,//; s/$/,/'
  echo '};'
  echo 'static const unsigned waiting_h264_len = sizeof waiting_h264;'
} > "$here/waiting_h264.h"
ls -l w.h264 | awk '{print $5 " bytes"}'
