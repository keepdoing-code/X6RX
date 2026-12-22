# Трек А: cross-сборка SBC-GUI (armhf) в контейнере на этом Mac (arm64),
# для образа Armbian trixie Banana Pi M2 Zero. Память и зависимости — как в
# host/docker/Dockerfile, но multiarch armhf + кросс-тулчейн.
FROM debian:trixie
RUN dpkg --add-architecture armhf \
 && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      build-essential crossbuild-essential-armhf \
      cmake ninja-build pkg-config git curl ca-certificates bzip2 xz-utils \
      autoconf automake libtool ccache \
      libsqlite3-dev:armhf libnm-dev:armhf libdbus-glib-1-dev:armhf libdrm-dev:armhf \
      libxkbcommon-dev:armhf libpng-dev:armhf libjpeg-dev:armhf libsndfile1-dev:armhf \
      libudev-dev:armhf libpulse-dev:armhf libasound2-dev:armhf libgps-dev:armhf \
      libfftw3-dev:armhf libglib2.0-dev:armhf librtlsdr-dev:armhf \
      libspeexdsp-dev:armhf \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
