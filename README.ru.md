# X6RX — компактный автономный SDR-приёмник

X6RX — это самостоятельный **SDR-приёмник только для приёма** для одноплатных
компьютеров на Linux. Проект является развитием
**[OpenX6X00](https://github.com/Guru-RF/OpenX6X00)** — открытой прошивки для
Xiegu X6100/X6200 — и работает на плате
**Banana Pi M2 Zero + [RTL-SDR Blog V4](https://www.rtl-sdr.com/rtl-sdr-blog-v4-dongle/)**
с сенсорным экраном 800×480.

![Главный экран X6RX: настройка, S-метр и водопад на диапазоне 40 м](docs/screenshots/x6rx-main.png)

*Живой снимок экрана с Banana Pi M2 Zero и RTL-SDR Blog V4 · сенсорный экран 800×480.*

![3D-водопад X6RX на диапазоне 40 м](docs/screenshots/x6rx-3d.png)

*3D-водопад — диапазон 40 м, 7200 кГц, LSB.*

Интерфейс построен на LVGL; демодуляция, АРУ, спектр и водопад выполняются
программно. Тракт приёма: **2,56 Мвыб/с → FIR ÷10 → 256 квыб/с**.

## Возможности

- Программная демодуляция (AM/SSB/CW, FM/WFM), программная АРУ и RF-усиление.
- Спектр и водопад (2D и 3D), несколько скоростей и уровней зума.
- Цифровые виды, декодируемые на самой плате: FT8/FT4, WSPR, JS8, голос DMR, RADE/FreeDV, CW и RTTY.
- Поддержка Winlink/ARDOP и режима хоста Mercury.
- Позывные DX-кластера прямо на водопаде; управление по CAT и TCI.
- Встроенный веб-конфигуратор, темы и, при желании, голосовые объявления.

## Исходные проекты и библиотеки

Проект опирается на работу других авторов. Каждое название — ссылка на исходный проект:

- **[OpenX6X00](https://github.com/Guru-RF/OpenX6X00)** — открытая прошивка X6100/X6200 Джованни Риччарди IU1WXY / RF.Guru; X6RX — её RX-only порт на одноплатник.
- **[LVGL](https://github.com/gdyuldin/lvgl)** (вместе с [lv_drivers](https://github.com/lvgl/lv_drivers)) — встраиваемый GUI-фреймворк, на котором построен весь интерфейс.
- **[liquid-dsp](https://github.com/jgaeddert/liquid-dsp)** (v1.4.0) — цифровая обработка сигналов.
- **[ft8_lib](https://github.com/gdyuldin/ft8_lib)** — декодирование FT8/FT4.
- **[js8core](https://github.com/js8call/js8call)** — модем JS8 из JS8Call.
- **[wsprd](https://github.com/Guenael/rtlsdr-wsprd)** — декодер WSPR из WSJT-X (K1JT и K9AN).
- **[mbelib](https://github.com/szechyjs/mbelib)** — декодирование голоса AMBE+2 для DMR.
- **[ardopcf](https://github.com/pflarue/ardop)** — ВЧ-модем ARDOP.
- **[mercury](https://github.com/Rhizomatica/mercury)** — ВЧ-модем Mercury из проекта HERMES (Rhizomatica).
- **[RHVoice](https://github.com/RHVoice/RHVoice)** — синтез речи для голосовых объявлений.
- **[RADE](https://github.com/freedv/rade_c)** (FreeDV) вместе с **[Opus](https://github.com/xiph/opus)** — декодер цифрового голоса RADE.
- **[RTL-SDR Blog V4](https://www.rtl-sdr.com/rtl-sdr-blog-v4-dongle/)** — USB-приёмник, используемый как ВЧ-тракт.
- **[Banana Pi M2 Zero](https://www.banana-pi.org/)** — одноплатный компьютер, на котором работает приёмник.

Происхождение, закреплённые ревизии, авторы и лицензии компонентов описаны в
[docs/PROVENANCE.md](docs/PROVENANCE.md).

## Сборка

Все исходники находятся в этом репозитории — подмодули и вложенные клоны не
нужны, LVGL включён обычными файлами. Из корня проекта, с запущенным Docker:

```sh
track-a/run.sh image
track-a/run.sh liquid
track-a/run.sh deps
track-a/run.sh gui
track-a/make-artifacts.sh
```

Результат — в `track-a/out/`. Подготовка и установка на плату описаны в
[сборке и запуске](docs/BUILD-AND-DEPLOY.md).

## Документация

| Документ | Содержание |
|---|---|
| [Состояние](state.md) | Последняя проверенная сборка и точка продолжения |
| [Сборка и запуск](docs/BUILD-AND-DEPLOY.md) | Окружение, артефакты, установка, SSH, диагностика |
| [Архитектура](docs/ARCHITECTURE.md) | Потоки, DSP, аудио, спектр, водопад |
| [План](docs/FIX-PLAN.md) | Задачи и история исправлений |
| [Происхождение и лицензии](docs/PROVENANCE.md) | Исходные версии, авторство, лицензии компонентов |
| [Памятка агенту](AGENTS.md) | Правила работы с проектом |
| [Архив](archive/README.md) | Старые инструкции, исследования и резервные копии |

## Структура

- `src/` — приложение и бэкенд `hw/rtlsdr/`.
- `lvgl/`, `lv_drivers/`, `third-party/` — зависимости с исходными лицензиями.
- `rootfs/`, `images/`, `po/`, `sql/`, `themes/`, `assets/` — ресурсы и настройки.
- `track-a/`, `prepare-m2-zero.sh` — сборка и подготовка платы.
- `host/`, `tools/`, `webserver/` — разработка и вспомогательные инструменты.
- `docs/` — рабочая документация; `docs/upstream/` — справочники исходного проекта.
- `archive/` — материалы, не участвующие в текущей SBC-сборке.

## Лицензия

Исходная лицензия OpenX6X00 сохранена в [LICENSE](LICENSE) (LGPL 2.1).
Отдельные компоненты и ресурсы имеют собственные лицензии и ограничения;
подробности — [PROVENANCE.md](docs/PROVENANCE.md). Уведомления авторов сохранены.
