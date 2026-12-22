#!/bin/sh
# Трек А: cross-сборка SBC-GUI (armhf) внутри контейнера ox-sbc-cross.
# Версии зависимостей — те же, что в host/build.sh:
#   liquid-dsp v1.4.0, ft8_lib 73b0db8, boost 1.80 (headers).
# Кэш зависимостей: $DEPS_CACHE (том ox-sbc-deps) — если там есть готовые
# libliquid.so/libft8.so/boost, они не пересобираются.
#
# Аргумент — стадия (для чанкового запуска во foreground, по <600 с каждая):
#   liquid      — только liquid-dsp
#   deps        — ft8_lib + boost headers
#   gui         — deps из кэша в /usr + configure + сборка x6100_gui
#   all (default) — всё подряд
set -e
CC=arm-linux-gnueabihf-gcc
CXX=arm-linux-gnueabihf-g++
T=/tmp/deps-src
CACHE=${DEPS_CACHE:-/dev/null}
[ -d "$CACHE" ] || CACHE=/nonexistent
STAGE=${1:-all}

run_liquid() {
# 1) liquid-dsp v1.4.0 (autotools, кросс-хост) -> /usr
if [ ! -e /usr/lib/libliquid.so ]; then
    if [ -d "$CACHE/liquid" ]; then
        echo "== liquid-dsp 1.4.0 (из кэша)"
        cp "$CACHE"/libliquid* /usr/lib/
        cp -r "$CACHE/liquid" /usr/include/
    else
        echo "== liquid-dsp 1.4.0 (сборка, armhf)"
        rm -rf "$T/liquid-dsp"
        git clone -q --depth 1 --branch v1.4.0 https://github.com/jgaeddert/liquid-dsp.git "$T/liquid-dsp"
        cd "$T/liquid-dsp"
        ./bootstrap.sh > /dev/null
        # NEON-векторизация FIR-циклов на Cortex-A7: без этих флагов liquid-dsp
        # собирается generic-кодом (~5-10x медленнее на firfilt/firdecim);
        # -fassociative-math разрешает GCC редекцию sum += h*x (vmla.f32),
        # при этом IEEE-семантика в остальном коде сохраняется.
        ./configure --host=arm-linux-gnueabihf --prefix=/usr CC=$CC \
            CFLAGS="-O3 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -fassociative-math" > /dev/null
        make -j"$(nproc)" > /dev/null && make install > /dev/null
        # GUI включает <liquid/liquid.h>: если заголовок в корне include — в подкаталог
        if [ -f /usr/include/liquid.h ] && [ ! -d /usr/include/liquid ]; then
            mkdir -p /usr/include/liquid && cp /usr/include/liquid.h /usr/include/liquid/
        fi
        mkdir -p "$CACHE"
        cp /usr/lib/libliquid* "$CACHE"/ 2>/dev/null || true
        cp -r /usr/include/liquid "$CACHE"/ 2>/dev/null || true
    fi
fi
}

run_deps() {
# 2) ft8_lib (gdyuldin) -> /usr/lib + /usr/include/ft8lib
#    (SBC-ветка CMakeLists.txt ищет заголовки жёстко в /usr/include/ft8lib/)
if [ ! -e /usr/lib/libft8.so ]; then
    if [ -e "$CACHE/libft8.so" ]; then
        echo "== ft8_lib 73b0db8 (из кэша)"
        cp "$CACHE/libft8.so" /usr/lib/
        [ -d "$CACHE/ft8lib-include" ] && { rm -rf /usr/include/ft8lib; cp -r "$CACHE/ft8lib-include" /usr/include/ft8lib; } || true
    else
        echo "== ft8_lib 73b0db8 (сборка, armhf)"
        rm -rf "$T/ft8_lib"
        git clone -q https://github.com/gdyuldin/ft8_lib.git "$T/ft8_lib"
        cd "$T/ft8_lib" && git checkout -q 73b0db861dc41c7ca9f3dedc73ee148daa06dd0e
        make lib CC=$CC CFLAGS="-O2 -fPIC -D_GNU_SOURCE" LDFLAGS="-lm" > /dev/null
        cp .build/libft8.so /usr/lib/
        mkdir -p /usr/include/ft8lib && cp ft8/*.h /usr/include/ft8lib/
        mkdir -p "$CACHE"
        cp /usr/lib/libft8.so "$CACHE"/
        cp -r /usr/include/ft8lib "$CACHE/ft8lib-include"
    fi
fi

# 3) boost 1.80 headers (js8core) — arch-независимы, как в host/build.sh
if [ ! -d /usr/include/boost ]; then
    if [ -d "$CACHE/boost" ]; then
        echo "== boost 1.80 headers (из кэша)"
        cp -r "$CACHE/boost" /usr/include/
    else
        echo "== boost 1.80 headers (скачивание ~100 МБ)"
        curl -fsSL -o /tmp/boost.tar.bz2 \
            "https://archives.boost.io/release/1.80.0/source/boost_1_80_0.tar.bz2"
        tar xjf /tmp/boost.tar.bz2 --strip-components=1 -C /usr/include boost_1_80_0/boost
        mkdir -p "$CACHE" && cp -r /usr/include/boost "$CACHE/"
    fi
fi
}

run_gui() {
# 4) GUI: SBC_BUILD + rtlsdr, armhf cross
echo "== x6100_gui (SBC_BUILD=ON, HW_BACKEND=rtlsdr, armhf)"
export PKG_CONFIG_LIBDIR=/usr/lib/arm-linux-gnueabihf/pkgconfig:/usr/share/pkgconfig
export CC="$CC" CXX="$CXX"
mkdir -p /build
cmake -S /src -B /build -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=armv7 \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
    -DSBC_BUILD=ON -DHW_BACKEND=rtlsdr
cmake --build /build --target x6100_gui -j"$(nproc)"
echo "== done"
file /build/src/x6100_gui 2>/dev/null || ls -lh /build/src/x6100_gui
cp /build/src/x6100_gui /out/ && echo "binary -> /out/x6100_gui"
}

case "$STAGE" in
    liquid) run_liquid ;;
    deps)   run_deps ;;
    gui)    run_liquid; run_deps; run_gui ;;   # новый контейнер: deps из кэша в /usr
    all)    run_liquid; run_deps; run_gui ;;
    *) echo "неизвестная стадия: $STAGE (liquid|deps|gui|all)"; exit 2 ;;
esac
