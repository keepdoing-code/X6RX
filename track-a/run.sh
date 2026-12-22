#!/bin/sh
# Трек А: собрать контейнер (первый раз ~5 мин) и скроссить SBC-GUI (armhf).
#   track-a/run.sh            собрать образ + GUI (all)
#   track-a/run.sh image      только собрать образ
#   track-a/run.sh liquid|deps|gui   одна стадия (для чанкового запуска по <600 с)
# Бинарь появится в track-a/out/x6100_gui (на Mac), дальше — scp на плату.
#
# Кэш: liquid-dsp/ft8_lib/boost собираются один раз и кладутся в том ox-sbc-deps
# (build-gui.sh его проверяет); объекты CMake/ccache — в ox-sbc-build/ox-sbc-ccache.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(dirname "$HERE")
REPO=$ROOT
OUT=$HERE/out
mkdir -p "$OUT"

docker image inspect ox-sbc-cross >/dev/null 2>&1 || docker build -t ox-sbc-cross "$HERE"
STAGE=${1:-all}
if [ "$STAGE" = image ]; then echo "image ready: ox-sbc-cross"; exit 0; fi

docker run --rm \
    -v "$REPO":/src:ro \
    -v "$OUT":/out \
    -v "$HERE":/ta:ro \
    -v ox-sbc-deps:/cache \
    -v ox-sbc-build:/build \
    -v ox-sbc-ccache:/root/.ccache \
    -e CCACHE_DIR=/root/.ccache \
    -e DEPS_CACHE=/cache \
    ox-sbc-cross /bin/sh /ta/build-gui.sh "$STAGE"

if [ "$STAGE" = gui ] || [ "$STAGE" = all ]; then
    echo "GUI: $OUT/x6100_gui"
    ls -lh "$OUT/"
fi
