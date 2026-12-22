# X6RX: сборка, перенос и запуск — инструкция «с нуля»

Пошагово: как из чистого окружения на Mac собрать GUI, сделать артефакты,
подготовить Banana Pi M2 Zero и запустить приёмник. Всё, что делается руками и
командами, — здесь; справочные детали — по ссылкам в конце.

> Коротко (для тех, кто уже в теме): `track-a/run.sh gui` →
> `track-a/make-artifacts.sh` → скопировать 4 файла на плату →
> `sh prepare-m2-zero.sh` → `systemctl enable --now x6100-gui`.

---

## 0. Как это устроено

```
Mac (сборка)                                Banana Pi M2 Zero (запуск)
────────────────────────────────            ────────────────────────────────────
X6RX (исходники в корне)                    Armbian trixie, armhf
  src/, lvgl/, third-party/                /usr/local/bin/x6100_gui
        │ cmake -DSBC_BUILD=ON              /usr/local/lib/{libliquid,libft8}.so
        │      -DHW_BACKEND=rtlsdr          /usr/share/x6100/…  (share-данные)
        ▼                                   RTL-SDR Blog V4 (USB)
Docker ox-sbc-cross (кросс armhf)           systemd: x6100-pulseaudio + x6100-gui
        │
        ▼
track-a/out/  → 4 артефакта  ──scp/ssh──▶  prepare-m2-zero.sh
```

Компилятор ARM живёт в Docker-образе `ox-sbc-cross`; зависимости (liquid-dsp,
ft8_lib, boost) — в томе `ox-sbc-deps`, поэтому пересборки дешёвые.
На плате — свой systemd (Armbian), GUI и root-PulseAudio поднимаются юнитами.

---

## 1. Предпосылки

**Железо**
- Banana Pi M2 Zero (Allwinner H2+, Cortex-A7 NEON), БП 5 В 2.5–3 А, microSD ≥16 ГБ.
- 5" HDMI-монитор с родным разрешением **800×480** (тач — evdev), USB-хаб.
- RTL-SDR Blog V4.

**Софт на Mac/ПК**
- Docker Desktop (запущен; проверка: `docker info`).
- `git`, `xz` (распаковка образа), `sqlite3` (сборка `params.default.db`; в macOS из коробки),
  `ssh`/`scp`.
- ~10 ГБ свободно под образ Docker и кэш.

**Репозиторий.** Все исходники GUI и LVGL находятся в X6RX обычными файлами.
Отдельный клон OpenX6X00 и инициализация подмодулей не нужны.
Все команды этого руководства запускаются из корня X6RX:

```sh
test -f CMakeLists.txt
test -f src/hw/rtlsdr/hw_rtlsdr.c
test -f lvgl/CMakeLists.txt
```

Версии исходных проектов и лицензии — [PROVENANCE.md](PROVENANCE.md).

---

## 2. Сборка GUI (Трек A, Docker cross-build)

Обёртка — `track-a/run.sh`. Первый запуск соберёт образ `ox-sbc-cross`
(~5 мин). Стадии разбиты так, чтобы каждая укладывалась в <600 с во foreground
(удобно запускать по одной и «докатывать» при обрыве):

```sh
track-a/run.sh image     # только собрать образ ox-sbc-cross
track-a/run.sh liquid    # liquid-dsp v1.4.0  → том ox-sbc-deps (~4 мин)
track-a/run.sh deps      # ft8_lib + boost     → том ox-sbc-deps (~4 мин)
track-a/run.sh gui       # deps из кэша → configure → сборка x6100_gui (~4 мин)
```

Что важно знать:
- `gui` в свежем контейнере сам разворачивает deps из тома `ox-sbc-deps` в `/usr`
  (контейнер каждый раз новый), поэтому повторный `run.sh gui` не пересобирает
  библиотеки.
- Тома: `ox-sbc-deps` (зависимости), `ox-sbc-build` (объекты CMake), `ox-sbc-ccache`
  (ccache) — переживают перезапуски.
- Флаги сборки: `-DSBC_BUILD=ON -DHW_BACKEND=rtlsdr`, компилятор
  `arm-linux-gnueabihf-gcc`, `-mcpu=cortex-a7 -mfpu=neon-vfpv4`.
- Результат — `track-a/out/x6100_gui` (**с debug**, ~62 МБ; на плату не нужен —
  его strip’ает следующий шаг).

Каталог `track-a/out/` в `.gitignore` — в git не попадает.

---

## 3. Артефакты для платы

Нужны **4 файла**. Удобнее всего одним скриптом:

```sh
track-a/make-artifacts.sh
```

Он делает:
1. strip бинаря → `x6100_gui.stripped` (ELF ARM, ~13 МБ);
2. копирует `libliquid.so` и `libft8.so` из тома `ox-sbc-deps`;
3. собирает `x6100-share.tar.gz` — данные GUI (шрифты, иконки, `i18n`,
   `params.default.db`, `cty.dat`, `images`, тексты лицензий) с путями `usr/share/x6100/…`.

| Артефакт | Размер | Куда на плате |
|---|---|---|
| `x6100_gui.stripped` | ~13 МБ | `/usr/local/bin/x6100_gui` |
| `libliquid.so` | ~0.8–2.5 МБ | `/usr/local/lib` + `ldconfig` |
| `libft8.so` | 73 420 Б | `/usr/local/lib` + `ldconfig` |
| `x6100-share.tar.gz` | ~3 МБ (218 путей) | `tar -xzf … -C /` → `/usr/share/x6100` |

<details>
<summary>Устройство упаковки (справочно)</summary>

Для полного пакета с лицензиями используй `track-a/make-artifacts.sh`.
Ниже — базовые операции над бинарником и ресурсами:

```sh
OUT=track-a/out
# strip
docker run --rm -v "$PWD/$OUT":/out ox-sbc-cross \
  sh -c 'arm-linux-gnueabihf-strip -o /out/x6100_gui.stripped /out/x6100_gui'
# библиотеки
docker run --rm -v ox-sbc-deps:/cache -v "$PWD/$OUT":/out ox-sbc-cross \
  sh -c 'cp -L /cache/libliquid.so /out/ ; cp -L /cache/libft8.so /out/'
# share-данные
R=.; S=$(mktemp -d); mkdir -p "$S/usr/share/x6100"
cp -R "$R/rootfs/usr/share/x6100/." "$S/usr/share/x6100/"
rm -f "$S/usr/share/x6100/"{base_releases.txt,update.pub}
cp -R "$R/images" "$S/usr/share/x6100/"
cp "$R/third-party/cty/cty.dat" "$S/usr/share/x6100/"
mkdir -p "$S/usr/share/x6100/i18n"
for l in $(grep -v '^#' "$R/po/LINGUAS"); do cp "$R/po/$l.po" "$S/usr/share/x6100/i18n/"; done
sqlite3 "$S/usr/share/x6100/params.default.db" < "$R/sql/params.sql"
( cd "$S" && tar -czf "$OLDPWD/$OUT/x6100-share.tar.gz" usr )
```

`params.default.db` — база `version=1`; при первом старте GUI доигрывает миграции
до текущей версии (сейчас 20), поэтому свежая карта сама получает новые бэнды и
глобальный ATT/PRE/AGC.

</details>

> md5 `libliquid.so` может отличаться от «эталонного» — это нормально:
> библиотека собирается из liquid-dsp v1.4.0 с флагами
> `-O3 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -fassociative-math`. Для сверки версии
> на плате есть `md5sum`.

---

## 4. Образ ОС на microSD

Образ лежит в корне проекта (в git не хранится, `*.img.xz` в `.gitignore`):

```
Armbian_community_26.11.0-trunk.137_Bananapim2zero_trixie_current_6.18.64_minimal.img.xz
```

```sh
IMG=Armbian_community_26.11.0-trunk.137_Bananapim2zero_trixie_current_6.18.64_minimal.img
xz -t "$IMG.xz"                       # проверка целостности архива
xz -dk "$IMG.xz"                      # распаковать → .img
# запись (подставь свой диск: macOS — /dev/rdisk4, Linux — /dev/sdX):
sudo dd if="$IMG" of=/dev/rdisk4 bs=4m status=progress
sync
```

Дальше — microSD в плату, питание. Первый запуск Armbian имеет нюансы:
**у M2 Zero нет Ethernet**, а изображение — через **mini-HDMI** (или UART-консоль).
Сеть поднимается по Wi-Fi. Полный разбор первого запуска (первый вход, смена
пароля, сеть без Ethernet, UART, типовые сбои) — в
[BPI-M2-ZERO-SETUP.md](BPI-M2-ZERO-SETUP.md).

---

## 5. Первый вход и перенос артефактов

```sh
ssh root@192.168.1.201          # пароль Armbian по умолчанию: 123 (сменить!)
# жив ли: uname -a ; cat /etc/armbian-release ; lsusb | grep -i 0bda
```

- **Сеть без Ethernet.** M2 Zero — только Wi-Fi (2,4 ГГц). Headless — заранее
  `armbian_first_run.txt` на boot-разделе карты; уже в системе — экранный мастер
  или `nmcli device wifi connect`. Подробно — [BPI-M2-ZERO-SETUP.md](BPI-M2-ZERO-SETUP.md) §5.
- **Пароль root** по умолчанию `123` — обязательная смена при первом входе
  (`armbian-firstlogin`), затем `passwd`. SSH-ключи — `ssh-copy-id`.
- **Нет изображения/клавиатуры?** UART-консоль: 3,3 В, **115200 8N1**, обычно
  `/dev/ttyS0` — [BPI-M2-ZERO-SETUP.md](BPI-M2-ZERO-SETUP.md) §3.

Закинуть артефакты и скрипт подготовки в `/root/x6100`:

```sh
ssh root@192.168.1.201 'mkdir -p /root/x6100'
scp track-a/out/{x6100_gui.stripped,libliquid.so,libft8.so,x6100-share.tar.gz} \
    prepare-m2-zero.sh root@192.168.1.201:/root/x6100/
```

**Если scp тормозит/блокируется** — передавай бинарь через stdin самого ssh
(надёжнее, ~10 с на 13 МБ):

```sh
ssh root@192.168.1.201 'cat > /tmp/x6100_gui.new && chmod +x /tmp/x6100_gui.new' \
    < track-a/out/x6100_gui.stripped
```

Автоматизация без интерактивного пароля (SSH_ASKPASS, без TTY):

```sh
printf '#!/bin/sh\necho 123\n' > /private/tmp/ap.sh && chmod +x /private/tmp/ap.sh
SSH_ASKPASS=/private/tmp/ap.sh SSH_ASKPASS_REQUIRE=force \
  ssh -o StrictHostKeyChecking=no root@192.168.1.201 '<команда>' < /dev/null
```

---

## 6. Подготовка платы

На плате от root (скрипт **идемпотентный** — можно запускать повторно):

```sh
ssh root@192.168.1.201 'sh /root/x6100/prepare-m2-zero.sh'
```

Что он делает (подробно — в `setup-bpi-m2-zero-gui.md`):
1. ставит apt-зависимости бинарника (список снят по `readelf NEEDED`);
2. прописывает `disp_mode=800x480p30` в `/boot/armbianEnv.txt` (другой монитор —
   `SCREEN_MODE=640x480p30 sh prepare-m2-zero.sh`; **действует после перезагрузки**);
3. блокирует DVB-драйверы Realtek (`dvb_usb_rtl28xxu`, `rtl2832_sdr`) и ставит
   udev-правило на RTL-SDR;
4. ставит `x6100_gui` и библиотеки, распаковывает share-данные;
5. создаёт юниты `x6100-pulseaudio` (+ watchdog) и `x6100-gui` (автозапуск;
   отключается флагом `--no-autostart`);
6. чинит USB-шину (гаджет `g_serial` на OTG-порту, «залипший» порт донгла);
7. проверяет `ldd` — все ли библиотеки нашлись.

---

## 7. Запуск и проверка

Автозапуск уже включён скриптом; включить/запустить вручную:

```sh
ssh root@192.168.1.201 'systemctl enable --now x6100-gui'
ssh root@192.168.1.201 'systemctl status x6100-gui'
ssh root@192.168.1.201 'journalctl -u x6100-gui -f'
```

Ручной разовый запуск (без юнита):

```sh
ssh root@192.168.1.201 'XDG_RUNTIME_DIR=/run/x6100-pulse HOME=/root /usr/local/bin/x6100_gui'
```

**Признаки нормы** (в журнале):
- `RTL-SDR Blog V4 Detected`, `Exact sample rate is: …`;
- `hw_rtlsdr: RTL-SDR #0 open, … Hz`;
- `Allocating 15 zero-copy buffers`;
- `audio_init: … Connected` (PulseAudio на месте);
- нет `stalled` / `Resetting` / `open again`;
- на экране — спектр и водопад.

Быстрая автопроверка (GUI честно живёт 30 с, затем таймаут → `rc=124`):

```sh
ssh root@192.168.1.201 \
  'XDG_RUNTIME_DIR=/run/x6100-pulse timeout 30 /usr/local/bin/x6100_gui >/tmp/gui.log 2>&1; \
   echo rc=$?; grep -aE "Blog V4|Exact sample|hw_rtlsdr|zero-copy|audio_init|stalled|Resetting" /tmp/gui.log'
```

Первый старт показывает **мастер настройки** (язык/позывной/время) — это
нормально, приём под ним идёт. Без тача пройти можно двумя ESC с USB-клавиатуры
за 4 с («Skip the guide?»).

---

## 8. Быстрый цикл: обновить только GUI

После правки кода в `repos/OpenX6X00` пересобрать и залить — 3 команды:

```sh
track-a/run.sh gui                       # пересборка (кэш → быстро)
docker run --rm -v "$PWD/track-a/out":/out ox-sbc-cross \
  sh -c 'arm-linux-gnueabihf-strip -o /out/x6100_gui.stripped /out/x6100_gui'
md5 track-a/out/x6100_gui.stripped       # локальный эталон
```

Залить и перезапустить (**сначала stop — иначе «Text file busy»**):

```sh
ssh root@192.168.1.201 'cat > /tmp/x6100_gui.new && chmod +x /tmp/x6100_gui.new' \
    < track-a/out/x6100_gui.stripped
ssh root@192.168.1.201 'systemctl stop x6100-gui; sleep 1; \
  cp /tmp/x6100_gui.new /usr/local/bin/x6100_gui; chmod 755 /usr/local/bin/x6100_gui; \
  systemctl start x6100-gui; sleep 2; systemctl is-active x6100-gui; \
  md5sum /usr/local/bin/x6100_gui'
```

Сверь `md5sum` на плате с локальным `md5` — должны совпасть.

---

## 9. Полезное

**Переменные окружения рантайма** (бэкенд `hw/rtlsdr/hw_rtlsdr.c`):
`RTLSDR_INVERT` (конъюгировать IQ; по умолчанию 1 — если водопад зеркалит, ставь 0),
`RTLSDR_INDEX`, `RTLSDR_PPM`, `RTLSDR_GAIN`, `RTLSDR_IQ` (запись IQ в файл вместо
эфира).

**Настройки и миграции.** БД платы — `/mnt/data/params.db` (таблицы `params`,
`bands`, `band_params`, `version`). Свежая база собирается из
`sql/params.sql` (version=1); при запуске GUI применяет миграции
`src/params/migrations.c` до текущей версии (сейчас **20**). `sqlite3` на плате нет,
но есть `python3` с модулем `sqlite3`:

```sh
ssh root@192.168.1.201 "python3 - <<'PY'
import sqlite3; c=sqlite3.connect('/mnt/data/params.db')
print('version', c.execute('select id from version').fetchone())
print(c.execute('select id,name from bands where id>=113 order by id').fetchall())
PY"
```

**Сеть/порты:** `192.168.1.201`, root/123, hostname `earth.local`; сервисы —
rigctld 4532, TCI 50001, remote 50002.

**Трек B (Buildroot → `firmware.img`)** — не начат.

---

## 10. Типичные проблемы

Исторический разбор настройки платы — [BPI-M2-ZERO-SETUP.md](BPI-M2-ZERO-SETUP.md).
Актуальные основные случаи:

- **`usb_open error -1`, донгл не открывается после сбоя.** V4 «залипает»;
  перезагрузка платы не помогает (запитанный хаб держит питание). Лечит реинициализация
  EHCI: `echo 1c1a000.usb > /sys/bus/platform/drivers/ehci-platform/unbind; sleep 2;`
  `echo 1c1a000.usb > /sys/bus/platform/drivers/ehci-platform/bind` — или recycle
  питания хаба.
- **Звук не коннектится.** Нужен root-PulseAudio:
  `systemctl status x6100-pulseaudio` (сокет `/run/x6100-pulse/pulse/native`).
  Не трогай pulse пользователя `sa` — это чужой процесс.
- **Юнит `active`, а экран пустой/«мёртвая консоль».** Устаревший бинарь
  (историческая причина — `rtlsdr_read_async()` в главном потоке). Обнови бинарь
  (§8) и `systemctl restart x6100-gui`.
- **«Шире экрана»/растянуто.** `disp_mode` в `/boot/armbianEnv.txt` не совпадает с
  родным разрешением монитора; проверь `/sys/class/graphics/fb0/virtual_size`.
- **Первый старт: `No results for load`, `amixer AIF1 …`, rotary-knob errors** —
  benign (нет части ALSA-контролов/ручек на SBC).
- **Экран светится, но кадр «завис» (тач/кнопки молчат).** `screen_off_always=1`
  при отсутствии `/sys/class/backlight` отключает инвалидацию LVGL. Сбрось в
  `/mnt/data/params.db`: `screen_off_always=0`.

---

*См. также:* [состояние](../state.md), [архитектура](ARCHITECTURE.md),
[план доработок](FIX-PLAN.md), [памятка агенту](../AGENTS.md).
