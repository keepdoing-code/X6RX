#!/bin/bash
#
# prepare-m2-zero.sh — подготовка чистой ОС (Armbian trixie, armhf) на Banana Pi M2 Zero
#                      для запуска GUI x6100 (RX-only, приёмник RTL-SDR Blog V4).
#
# Что делает (идемпотентно — можно запускать повторно):
#   1. Ставит apt-зависимости бинарника x6100_gui (точный список по readelf NEEDED).
#   2. Прописывает disp_mode в /boot/armbianEnv.txt (родное разрешение монитора;
#      по умолчанию 800x480p30, переопределяется: SCREEN_MODE=640x480p30 sh …).
#   3. Блокирует DVB-драйверы Realtek (dvb_usb_rtl28xxu, rtl2832_sdr), чтобы отдавать донгл GUI.
#   4. Ставит udev-правило на RTL-SDR (0bda:2838 / 0bda:2832).
#   5. Устанавливает x6100_gui -> /usr/local/bin; libliquid.so + libft8.so -> /usr/local/lib (+ldconfig).
#   6. Распаковывает x6100-share.tar.gz -> /usr/share/x6100.
#   7. Создаёт и включает root-PulseAudio systemd-юнит (GUI требует /run/x6100-pulse/pulse/native).
#   8. Создаёт systemd-юнит x6100-gui (автозапуск по умолчанию; --no-autostart отключает).
#   9. USB-шина: (a) если OTG-порт занят USB-гаджетом (g_serial в /etc/modules
#      или загружен) — отключает его (комментарий + blacklist + rmmod) и
#      подсказывает про usbhost-оверлей; (b) восстанавливает USB-порт донгла,
#      если тот «залип» (dmesg «cannot reset», «usb_open error»): перепривязка
#      EHCI-контроллера (1c1a000.usb).
#  10. Проверяет результат: ldd — все ли библиотеки на месте.
#
# Использование (на плате, от root):
#   sh prepare-m2-zero.sh [КАТАЛОГ_АРТЕФАКТОВ] [--no-autostart]
#
# Артефакты (со сборкой track-a/out/ на Mac): x6100_gui.stripped, libliquid.so, libft8.so,
# x6100-share.tar.gz. По умолчанию скрипт ищет их в своём каталоге.
#
# Пример переноса на плату (с Mac, где лежат track-a/out/):
#   scp track-a/out/{x6100_gui.stripped,libft8.so,libliquid.so,x6100-share.tar.gz} \
#       prepare-m2-zero.sh  root@192.168.1.201:/root/x6100/
#   ssh root@192.168.1.201 'sh /root/x6100/prepare-m2-zero.sh'
#
set -euo pipefail

log()  { printf '\033[1;32m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[!]  \033[0m %s\n' "$*"; }
die()  { printf '\033[1;31m[ошибка]\033[0m %s\n' "$*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] || die "Запускай от root:  sudo sh $0"

# ---------- аргументы ----------
AUTOSTART=1
ARTIFACT_DIR=""
for a in "$@"; do
    case "$a" in
        --no-autostart) AUTOSTART=0 ;;
        -h|--help)      sed -n '2,26p' "$0"; exit 0 ;;
        *)              ARTIFACT_DIR="$a" ;;
    esac
done

# ---------- каталог с артефактами ----------
if [ -z "$ARTIFACT_DIR" ]; then
    ARTIFACT_DIR="$(cd "$(dirname "$0")" && pwd)"
fi
GUI_BIN="$ARTIFACT_DIR/x6100_gui.stripped"
LIBLIQUID="$ARTIFACT_DIR/libliquid.so"
LIBFT8="$ARTIFACT_DIR/libft8.so"
SHARE_TGZ="$ARTIFACT_DIR/x6100-share.tar.gz"
for f in "$GUI_BIN" "$LIBLIQUID" "$LIBFT8" "$SHARE_TGZ"; do
    [ -f "$f" ] || die "Нет артефакта: $f  (положи его в $ARTIFACT_DIR)"
done
log "Каталог артефактов: $ARTIFACT_DIR"

# ---------- 1. apt-зависимости ----------
# Точное соответствие NEEDED-библиотек бинарника (проверено dpkg -S на плате, trixie armhf):
#   librtlsdr.so.0   -> librtlsdr0        libnm.so.0        -> libnm0
#   libpng16.so.16   -> libpng16-16t64    libsndfile.so.1   -> libsndfile1
#   libudev.so.1     -> libudev1          libpulse.so.0     -> libpulse0
#   libpulse-simple  -> libpulse0         libjpeg.so.62     -> libjpeg62-turbo
#   libgio/gobj/glib -> libglib2.0-0t64   libgps.so.30      -> libgps30t64
#   libsqlite3.so.0  -> libsqlite3-0      libfftw3f.so.3    -> libfftw3-single3
#   libxkbcommon.so.0-> libxkbcommon0     libdrm.so.2       -> libdrm2
#   libstdc++.so.6   -> libstdc++6        libgcc_s.so.1     -> libgcc-s1
#   (+ libc6/libm — база). PulseAudio + alsa-utils — рантайм-аудио (GUI стучится в pulse и amixer).
#   libspeexdsp1 — NR-шумодав (rx_demod, speex_preprocess; опционален: без него GUI работает,
#   NR не включается). Ставим всегда, чтобы пересборка с NR не требовала повторной подготовки.
PKGS="librtlsdr0 libnm0 libpng16-16t64 libsndfile1 libudev1 libpulse0 \
libjpeg62-turbo libglib2.0-0t64 libgps30t64 libsqlite3-0 libfftw3-single3 \
libxkbcommon0 libdrm2 libstdc++6 libgcc-s1 libspeexdsp1 \
pulseaudio alsa-utils pulseaudio-utils"
log "1/10  apt: обновляю списки пакетов…"
apt-get update -y || warn "1/10  apt-get update не прошёл — списки пакетов могут быть устаревшими"
log "1/10  apt: ставлю зависимости…"
# shellcheck disable=SC2086
if ! apt-get install -y --no-install-recommends $PKGS; then
    warn "1/10  часть пакетов не установилась — шаг 10 (ldd) покажет, каких библиотек не хватает"
fi

# ---------- 2. разрешение экрана ----------
# boot.scr подставляет disp_mode в bootargs как disp.screen0_output_mode=${disp_mode}.
# Родное разрешение монитора по умолчанию — 800x480 (иначе консоль/GUI растянуты);
# для другого монитора: SCREEN_MODE=640x480p30 sh prepare-m2-zero.sh
SCREEN_MODE=${SCREEN_MODE:-800x480p30}
if ! printf '%s' "$SCREEN_MODE" | grep -Eq '^[0-9]+x[0-9]+(p[0-9]+)?$'; then
    warn "SCREEN_MODE='$SCREEN_MODE' не похоже на WxH[pNN] — оставляю 800x480p30"
    SCREEN_MODE=800x480p30
fi
case "$SCREEN_MODE" in
    *p*) ;;
    *)  SCREEN_MODE="${SCREEN_MODE}p30" ;;
esac
ENV_FILE=/boot/armbianEnv.txt
if [ -f "$ENV_FILE" ]; then
    if grep -q '^disp_mode=' "$ENV_FILE"; then
        sed -i "s|^disp_mode=.*|disp_mode=$SCREEN_MODE|" "$ENV_FILE"
    else
        printf 'disp_mode=%s\n' "$SCREEN_MODE" >> "$ENV_FILE"
    fi
    log "2/10  экран: disp_mode=$SCREEN_MODE в $ENV_FILE (вступит в силу после перезагрузки)"
else
    warn "2/10  нет $ENV_FILE — пропусти пункт экрана (проверь загрузчик вручную)"
fi

# ---------- 3. blacklist DVB-драйверов ----------
# Иначе ядро забирает RTL2838 под DVB-T и GUI не сможет открыть донгл.
mkdir -p /etc/modprobe.d
cat > /etc/modprobe.d/blacklist-rtl-sdr.conf <<'EOF'
blacklist dvb_usb_rtl28xxu
blacklist rtl2832_sdr
EOF
log "3/10  blacklist DVB-драйверов Realtek записан"

# ---------- 4. udev-правило на RTL-SDR ----------
cat > /etc/udev/rules.d/98-rtl-sdr.rules <<'EOF'
# RTL-SDR (Realtek RTL2838) — доступ без root. GUI работает от root, но правило
# полезно, если будешь запускать его от обычного пользователя.
SUBSYSTEM=="usb", ATTRS{idVendor}=="0bda", ATTRS{idProduct}=="2838", MODE="0666", GROUP="plugdev"
SUBSYSTEM=="usb", ATTRS{idVendor}=="0bda", ATTRS{idProduct}=="2832", MODE="0666", GROUP="plugdev"
EOF
udevadm control --reload-rules 2>/dev/null || true
log "4/10  udev-правило на RTL-SDR установлено"

# ---------- 5. бинарь + собранные библиотеки ----------
install -D -m 0755 "$GUI_BIN" /usr/local/bin/x6100_gui
install -D -m 0644 "$LIBLIQUID" /usr/local/lib/libliquid.so
install -D -m 0644 "$LIBFT8"    /usr/local/lib/libft8.so
ldconfig
log "5/10  x6100_gui -> /usr/local/bin; libliquid/libft8 -> /usr/local/lib (ldconfig)"

# ---------- 6. share-данные ----------
# TAR с путями вида usr/share/x6100/… — распаковываем корнем /.
tar -xzf "$SHARE_TGZ" -C /
log "6/10  share-данные распакованы в /usr/share/x6100"

# ---------- 7. root-PulseAudio ----------
# GUI (root, XDG_RUNTIME_DIR=/run/x6100-pulse) подключается к /run/x6100-pulse/pulse/native.
# Выделенный каталог, а не /run/user/0: logind при завершении любой root-сессии
# (cron @reboot, SSH login/logout) стирает /run/user/0 и убивает GUI по
# «PulseAudio gone». Dedicated-каталог logind не трогает — привязки к сессиям нет.
cat > /etc/systemd/system/x6100-pulseaudio.service <<'EOF'
[Unit]
Description=PulseAudio для GUI x6100 (root-сессия)
Documentation=man:pulseaudio(1)
After=sound.target

[Service]
Type=simple
Environment=XDG_RUNTIME_DIR=/run/x6100-pulse
Environment=HOME=/root
ExecStartPre=/bin/mkdir -p /run/x6100-pulse
ExecStartPre=/bin/chmod 0700 /run/x6100-pulse
ExecStart=/usr/bin/pulseaudio --daemonize=no --exit-idle-time=-1
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF
# Watchdog (страховка): если сокет pulse пропал, а юнит остаётся «active»
# (Restart не срабатывает), timer каждые 5с пересоздаёт каталог и рестартит pulse.
cat > /etc/systemd/system/x6100-pulse-watch.service <<'EOF'
[Unit]
Description=Watchdog: восстановление сокета root-PulseAudio

[Service]
Type=oneshot
ExecStart=/bin/sh -c 'if [ ! -S /run/x6100-pulse/pulse/native ]; then mkdir -p /run/x6100-pulse; chmod 0700 /run/x6100-pulse; systemctl restart x6100-pulseaudio.service; fi'
EOF
cat > /etc/systemd/system/x6100-pulse-watch.timer <<'EOF'
[Unit]
Description=Timer: watchdog сокета root-PulseAudio (каждые 5с)

[Timer]
OnBootSec=30
OnUnitActiveSec=5
AccuracySec=100ms

[Install]
WantedBy=timers.target
EOF
systemctl daemon-reload
if systemctl enable --now x6100-pulseaudio.service; then
    log "7/10  root-PulseAudio: юнит создан и запущен"
else
    warn "7/10  pulseaudio-юнит создан, но не стартовал — смотри: journalctl -u x6100-pulseaudio"
fi
if systemctl enable --now x6100-pulse-watch.timer; then
    log "7/10  watchdog pulse-сокета: таймер включён (авто-рестарт при стирании /run/x6100-pulse)"
else
    warn "7/10  watchdog-таймер не включился — смотри: systemctl status x6100-pulse-watch.timer"
fi

# ---------- 8. systemd-юнит GUI ----------
cat > /etc/systemd/system/x6100-gui.service <<'EOF'
[Unit]
Description=X6100 RTL-SDR GUI (RX, спектр)
After=x6100-pulseaudio.service multi-user.target
Wants=x6100-pulseaudio.service
StartLimitIntervalSec=0

[Service]
Type=simple
Environment=XDG_RUNTIME_DIR=/run/x6100-pulse
Environment=HOME=/root
# fbcon не должен рисовать поверх GUI: отвязываем консоль от frame buffer device
# (в sysfs name имеет вид "(M) frame buffer device" — сравниваем подстрокой)
ExecStartPre=/bin/sh -c 'for v in /sys/class/vtconsole/vtcon*; do case "$(cat "$v/name" 2>/dev/null)" in *"frame buffer device"*) echo 0 > "$v/bind" 2>/dev/null;; esac; done; true'
ExecStart=/usr/local/bin/x6100_gui
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
if [ "$AUTOSTART" -eq 1 ]; then
    systemctl enable x6100-gui.service
    log "8/10  юнит x6100-gui создан и включён (автозапуск). Запуск сейчас: systemctl start x6100-gui"
else
    log "8/10  юнит x6100-gui создан (без автозапуска). Включить: systemctl enable --now x6100-gui"
fi

# ---------- 9. USB-шина: режим OTG-порта (host/gadget) + rebind EHCI ----------
# 9a. Если порт захватил USB-гаджет (образ загрузил g_serial — плата видна ПК
#     как виртуальный COM-порт), клавиатура/хаб на порту не видны и не
#     получают питание. Отключаем идемпотентно: комментарий в /etc/modules,
#     modprobe-blacklist, rmmod если загружен; сообщаем про usbhost-оверлей.
if lsmod 2>/dev/null | awk '{print $1}' | grep -qx 'g_serial' ||
   { [ -f /etc/modules ] && grep -qE '^[[:space:]]*g_serial([[:space:]]|$)' /etc/modules; }; then
    if [ -f /etc/modules ]; then
        sed -i -E 's/^([[:space:]]*)g_serial([[:space:]]*)$/\1#g_serial\2/' /etc/modules
    fi
    mkdir -p /etc/modprobe.d
    echo 'blacklist g_serial' > /etc/modprobe.d/blacklist-g_serial.conf
    rmmod g_serial 2>/dev/null || true
    log "9a/10  USB: g_serial отключён (/etc/modules закомментирован, blacklist, выгружен)"
    warn "9a/10  перезагрузи плату — OTG-порт должен вернуться в host-режим"
else
    log "9a/10  USB: гаджет (g_serial) не найден — OTG-порт в host-режиме"
fi
USBHOST_DTBO=$(find /usr/lib/linux-image-* -name '*usbhost*.dtbo' -print -quit 2>/dev/null)
if [ -n "$USBHOST_DTBO" ]; then
    log "9a/10  найден usbhost-оверлей: $USBHOST_DTBO"
    warn "9a/10  если клавиатура/хаб всё ещё не виден — включи оверлей: добавь имя в overlays= в /boot/armbianEnv.txt, перезагрузка"
fi

# 9b. EHCI rebind (залипший порт донгла).
# На этой плате USB-порт донгла (1-1.4 за Terminus-хабом) может «залипнуть»:
# в dmesg бесконечные «cannot reset (err=-110)» / «Cannot enable. Maybe the
# USB cable is bad?», GUI сыплет «usb_open error -1». Перезагрузка платы и
# unbind/bind хаба НЕ лечат (unbind хаба даже хуже — I/O error и хаб отваливается).
# Лечит только перепривязка EHCI-контроллера: hub, клавиатура и донгл
# эмуерируются заново без ошибок. Проверка делается только на момент запуска
# скрипта: если порт залип уже после загрузки — перезапусти скрипт, rebind
# произойдёт сам.
EHCI_DEV=$(ls /sys/bus/platform/drivers/ehci-platform/ 2>/dev/null | grep '\.usb$' | head -n1 || true)
count_dongle() {
    n=0
    for f in /sys/bus/usb/devices/*/idProduct; do
        if [ "$(cat "$f" 2>/dev/null)" = "2838" ]; then n=$((n+1)); fi
    done
    printf '%s' "$n"
}
DONGLE=$(count_dongle)
if [ "$DONGLE" -eq 0 ] || dmesg 2>/dev/null | tail -n 200 | grep -q 'cannot reset'; then
    if [ -z "$EHCI_DEV" ]; then
        warn "9/10  USB-порт, похоже, залип, но ehci-platform-устройства не найдено — пропускаю"
    else
        log "9/10  USB: донгл не виден/ошибки порта — rebind EHCI ($EHCI_DEV)…"
        echo "$EHCI_DEV" > /sys/bus/platform/drivers/ehci-platform/unbind 2>/dev/null || true
        sleep 3
        echo "$EHCI_DEV" > /sys/bus/platform/drivers/ehci-platform/bind 2>/dev/null || true
        sleep 5
        DONGLE=$(count_dongle)
        if [ "$DONGLE" -ge 1 ]; then
            log "9/10  донгл снова на шине ✓"
        else
            warn "9/10  после rebind донгл не появился — проверь кабель/хаб/питание"
        fi
    fi
else
    log "9/10  USB: донгл на месте, ошибок порта нет — пропускаю"
fi

# ---------- 10. проверка ----------
log "10/10  проверка: все ли библиотеки нашлись…"
MISSING=$(ldd /usr/local/bin/x6100_gui 2>/dev/null | grep -c 'not found' || true)
if [ "$MISSING" -eq 0 ]; then
    log "10/10  ldd: всех библиотек хватает ✓"
else
    warn "10/10  ldd: не хватает $MISSING lib(ек) — см. ниже:"
    ldd /usr/local/bin/x6100_gui 2>/dev/null | grep 'not found' || true
fi

# краткая сводка состояния
echo
log "Готово. Сводка:"
echo "  пульс:    $(systemctl is-active x6100-pulseaudio.service 2>/dev/null)"
echo "  юнит GUI: $(systemctl is-enabled x6100-gui.service 2>/dev/null)"
echo "  донгл:    $(lsusb 2>/dev/null | grep -iE 'rtl|realtek' || echo 'V4 не виден (подключи/перезагрузи хаб)')"
echo
echo "Ручной запуск GUI:   XDG_RUNTIME_DIR=/run/x6100-pulse /usr/local/bin/x6100_gui"
echo "Автозапуск GUI:      systemctl enable --now x6100-gui"
echo "Остановка GUI:       systemctl stop x6100-gui"
echo "Статус/лог GUI:      systemctl status x6100-gui ; journalctl -u x6100-gui -f"
echo
warn "Если менял disp_mode — перезагрузи плату, чтобы разрешение вступило в силу."
