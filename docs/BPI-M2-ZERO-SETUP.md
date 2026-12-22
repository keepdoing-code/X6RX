# Первичный запуск Banana Pi M2 Zero (Armbian) — с нуля до сети

Дополнение к [BUILD-AND-DEPLOY.md](BUILD-AND-DEPLOY.md): там — сборка GUI на Mac
и установка на **уже работающую** плату; здесь — путь «с нуля»: от чистой microSD
до системы, готовой принять GUI (первый вход, сеть, SSH, проверка экрана, тача и
SDR). Пошагово, с точными командами и разбором типовых сбоев первого запуска.

> **Главный нюанс.** У Banana Pi M2 Zero **нет проводного Ethernet**: сеть — только
> по встроенному Wi-Fi (или USB-Ethernet на хабе). Отсюда два следствия, о которых
> идёт речь ниже: как **попасть в систему при первом запуске** (mini-HDMI + USB или
> UART-консоль) и как **поднять сеть без Ethernet** (`armbian_first_run.txt` до
> загрузки либо `nmcli`/экранный мастер уже в системе).

Проверено на живом железе (Armbian trixie, ядро 6.18.64, `bananapim2zero`, armhf).
Имена пакетов, `disp_mode` и переменные first-run взяты из рабочей платы и
первоисточника Armbian, а не выдуманы.

---

## 1. Что понадобится

Аппаратные характеристики — в справочнике: [плата](reference/banana-pi-m2-zero/README.md),
[дисплей](reference/tzt-5inch-lcd-display-b/README.md),
[RTL-SDR V4](reference/rtl-sdr-blog-v4/README.md).

| Компонент | Что именно | Зачем |
| --- | --- | --- |
| Banana Pi M2 Zero | Allwinner H2+/H3, 4 × Cortex-A7 NEON, 512 МБ RAM | носитель GUI |
| Питание | micro-USB, **5 В / 2,5–3 А** | запас на RTL-SDR и панель |
| microSD | **≥16 ГБ, класс A1/10** | система и БД |
| Дисплей | 5″ HDMI **800×480** с ёмкостным тачем (TZT MPI5001) | картинка и ввод |
| Переходник | **mini-HDMI → HDMI** | у платы нет полноразмерного HDMI |
| RTL-SDR | RTL-SDR Blog V4 (USB-A) | приём |
| USB | OTG-переходник micro-USB → USB-A + **запитанный хаб** | SDR и панель питаются от хаба |
| Клавиатура | USB (опционально) | проход мастера первого запуска |
| UART (если без дисплея) | USB-UART **3,3 В** (CP2102/CH340) | консоль, когда нет изображения |

Софт: образ Armbian
`Armbian_community_26.11.0-trunk.137_Bananapim2zero_trixie_current_6.18.64_minimal.img.xz`
(armhf, трикси, ядро sunxi 6.18.64). Артефакты GUI (`track-a/out/`) в образ не
входят — их переносят отдельно (§9).

---

## 2. Записать образ на microSD

```sh
xz -t Armbian_..._minimal.img.xz                  # целостность архива
shasum -a 256 Armbian_..._minimal.img.xz          # macOS; Linux: sha256sum
# сверь вывод со `sha256` рядом с файлом на странице сборки Armbian
xz -dk Armbian_..._minimal.img.xz                 # распаковать → .img
```

**macOS:**

```sh
diskutil list                      # найти карту, например /dev/disk4
diskutil unmountDisk /dev/disk4
sudo dd if=Armbian_..._minimal.img of=/dev/rdisk4 bs=4m status=progress
sync
diskutil eject /dev/disk4
```

**Linux:**

```sh
lsblk                              # найти карту, например /dev/sdX
sudo dd if=Armbian_..._minimal.img of=/dev/sdX bs=4M status=progress conv=fsync
sync
```

**Windows:** balenaEtcher, Rufus или 7-Zip + Win32DiskImager — писать именно
`.img`.

⚠️ Писать на **диск** (`/dev/rdisk4`, `/dev/sdX`), а не на раздел (`…s1`): иначе
или не загрузится, или запись пойдёт медленно. Не перепутай с диском системы.

---

## 3. Первый запуск: картинка и консоль

1. Вставить microSD, подключить дисплей через **mini-HDMI → HDMI**, подать питание.
2. Первая загрузка Armbian: ядро, автоматический **resize** файловой системы и
   **одна перезагрузка**. LED мигает, это занимает несколько минут — не выключай.
3. Если изображения нет — заходить по **UART-консоли** (ниже); она работает при
   любых проблемах с HDMI.

**UART-консоль (fallback):** на 3-pin колодку платы — `GND`, и перекрёстно
`TX`(платы)→`RX`(адаптера) и `RX`(платы)→`TX`(адаптера); уровень **3,3 В**,
питание 5 В **не подключать**. Скорость **115200, 8N1**.

```sh
# macOS: адаптер обычно /dev/tty.usbserial-* ; Linux: /dev/ttyUSB0
picocom -b 115200 /dev/tty.usbserial-0001        # или: screen /dev/ttyUSB0 115200
```

Консоль ядра на H2+ — обычно `/dev/ttyS0` (проверить: `dmesg | grep -i tty`).

---

## 4. Первый вход в Armbian

При первом входе (HDMI+клавиатура или UART) Armbian запускает
`armbian-firstlogin`: предлагает **сменить пароль root** (по умолчанию
`root` / `123`) и создать пользователя.

- **Смена пароля root — обязательна.** Пароль `123` из коробки знает каждый;
  меняй сразу (`passwd`) либо задай при первом входе.
- Наш пользовательский аккаунт — **`sa`**; его PulseAudio не трогать (это
  отдельный процесс, см. §7).
- Проверка «всё живое»:

```sh
uname -a                                   # 6.18.64…-sunxi
cat /etc/armbian-release                   # BOARD=bananapim2zero
lsusb | grep -i 0bda                        # 0bda:2838, если V4 вставлен
```

---

## 5. Сеть без Ethernet

M2 Zero не имеет Ethernet-порта: сеть — по встроенному **Wi-Fi**
(AP6212/K016, **только 2,4 ГГц**) либо по **USB-Ethernet** на хабе. Два пути.

### A. Headless — до первого запуска (`armbian_first_run.txt`)

На **отмонтированном boot-разделе** карты (macOS: `/Volumes/BOOT`; Linux:
`/media/$USER/armbian`) скопируй шаблон и впиши свои данные — применится **один
раз** при первом запуске, после чего файл удаляется:

```sh
cp /Volumes/BOOT/armbian_first_run.txt.template /Volumes/BOOT/armbian_first_run.txt
```

```ini
FR_general_delete_this_file_after_completion=1
FR_net_change_defaults=1
FR_net_ethernet_enabled=0          # Ethernet у платы нет
FR_net_wifi_enabled=1
FR_net_wifi_ssid='MyNet'
FR_net_wifi_key='пароль-сети'
FR_net_wifi_countrycode='RU'       # страна: каналы и мощность Wi-Fi
FR_net_use_static=0                # 0 = DHCP; 1 = статический адрес ниже
# FR_net_static_ip='192.168.1.201'
# FR_net_static_mask='255.255.255.0'
# FR_net_static_gateway='192.168.1.1'
# FR_net_static_dns='8.8.8.8 8.8.4.4'
```

> Если `armbian_first_run.txt.template` в образе нет — настрой сеть способом B
> (придётся сначала попасть в систему по UART/HDMI).

### B. Уже в системе

- **Экранный мастер OpenX6X00** (шаг «WiFi») — при наличии дисплея/тача; так же
  открывается кнопкой WiFi в окне настроек.
- **`nmcli`** (по UART-консоли или SSH):

```sh
nmcli device wifi list
nmcli device wifi connect 'MyNet' password 'пароль-сети'
nmcli connection show
```

Наш адрес в сети — **`192.168.1.201`**, hostname — **`earth.local`**. Статический
IP задаётся в `armbian-config` (Network) или:

```sh
nmcli con mod 'MyNet' ipv4.method manual \
  ipv4.addresses 192.168.1.201/24 ipv4.gateway 192.168.1.1 ipv4.dns 192.168.1.1
nmcli con up 'MyNet'
```

---

## 6. SSH и первичная настройка системы

```sh
ssh root@192.168.1.201        # пароль — тот, что задал в шаге 4
```

- **Ключи:** `ssh-copy-id root@192.168.1.201` либо вручную добавить свой
  публичный ключ в `/root/.ssh/authorized_keys` (права `700` на каталог, `600`
  на файл).
- **`armbian-config`** (TUI): locale и раскладка, timezone, **hostname
  `earth.local`**, сеть (статический IP), обновления.
- **Лишние сервисы** — отключить через `armbian-config` (Software) или
  `systemctl disable <unit>`. Консоль на экране (`console-getty`, `getty@tty1`)
  можно отключить: юнит GUI отвязывает fbcon от фреймбуфера сам
  (`BUILD-AND-DEPLOY.md` §6).

---

## 7. Подключение железа

- **RTL-SDR Blog V4** — в запитанный USB-хаб; проверка:

```sh
lsusb | grep -i 0bda          # 0bda:2838
```

- **DVB-драйверы ядра** (`dvb_usb_rtl28xxu`, `rtl2832_sdr`) блокируются скриптом
  подготовки (`prepare-m2-zero.sh`, шаг 3) — иначе ядро заберёт донгл под DVB-T и
  GUI его не откроет.
- **udev-правило** на SDR (`/etc/udev/rules.d/98-rtl-sdr.rules`, `0bda:2838` /
  `0bda:2832`) — ставит тот же скрипт (шаг 4); нужно для запуска без root.
- **Тачскрин** — ёмкостный (evdev), подключается micro-USB от панели; проверка:
  `cat /proc/bus/input/devices` (`wch.cn USB2IIC_CTP_CONTROL`) либо `evtest`.
- **OTG-порт** — если в образе загружен USB-гаджет `g_serial`, порт работает как
  COM у ПК, и клавиатура/хаб на нём не опрашиваются; `prepare-m2-zero.sh` его
  отключает (шаг 9a).
- **root-PulseAudio** — `x6100-pulseaudio.service`, сокет
  `/run/x6100-pulse/pulse/native`; создаёт тот же скрипт (шаг 7 скрипта). Чужой
  PulseAudio пользователя `sa` не останавливать.

---

## 8. Типичные сбои первого запуска

- **Плата не стартует, мигает только LED.** Питание (5 В ≥ 2,5 А, исправный
  кабель), карта вставлена до щелчка, образ записан на **диск** (`dd of=/dev/rdiskN`),
  а не на раздел.
- **Висит на u-boot.** Не тот образ или битая карта: перезаписать, брать сборку
  именно `Bananapim2zero` (не другую плату).
- **Нет изображения по HDMI.** Переходник/кабель mini-HDMI; `disp_mode` в
  `/boot/armbianEnv.txt` (по умолчанию `800x480p30`; загрузчик `boot.cmd`→
  `boot.scr` подставляет его как `disp.screen0_output_mode=${disp_mode}` —
  подробно `BUILD-AND-DEPLOY.md` §6). Нет монитора вообще — UART-консоль (§3).
- **Нет сети.** Ethernet-порта нет: настроить Wi-Fi (`armbian_first_run.txt` или
  `nmcli`); проверить, что сеть **2,4 ГГц** (K016 без 5 ГГц), верна `countrycode`
  и пароль.
- **OTG-порт: клавиатура/хаб не видны.** В образе загружен `g_serial` (режим
  gadget) — `prepare-m2-zero.sh` отключает (`BUILD-AND-DEPLOY.md` §6, шаг 9a).
- **`usb_open error -1`, донгл «залип».** Реинициализация EHCI (`1c1a000.usb`) —
  `BUILD-AND-DEPLOY.md` §10.
- **Звук не коннектится.** Нужен root-PulseAudio (`x6100-pulseaudio.service`) и
  сокет `/run/x6100-pulse/pulse/native` — `BUILD-AND-DEPLOY.md` §10.

---

## 9. Дальше — установка GUI

Перенести артефакты (`x6100_gui.stripped`, `libliquid.so`, `libft8.so`,
`x6100-share.tar.gz`) и прогнать `prepare-m2-zero.sh` — **§5–7
[BUILD-AND-DEPLOY.md](BUILD-AND-DEPLOY.md)**. Скрипт идемпотентный: ставит
зависимости, `disp_mode`, blacklist DVB, udev, библиотеки, share-данные, юниты
`x6100-pulseaudio` (+ watchdog) и `x6100-gui`, чинит USB-шину и проверяет `ldd`.

---

*См. также:* [состояние](../state.md), [сборка и запуск](BUILD-AND-DEPLOY.md),
[архитектура](ARCHITECTURE.md), [план доработок](FIX-PLAN.md),
[справочник по устройствам](reference/README.md).
