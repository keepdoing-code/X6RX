# X6RX — памятка агенту

Основная рабочая папка: `/Users/admin/Desktop/X6RX`.

Сначала читать `state.md`, затем нужный раздел `docs/BUILD-AND-DEPLOY.md`.
Исходники приложения — `src/`, бэкенд — `src/hw/rtlsdr/hw_rtlsdr.c`.
Это один самостоятельный репозиторий; вложенный OpenX6X00 клонировать не нужно.

## Правила

- Отвечать и документировать по-русски.
- Обновлять `state.md` и `docs/FIX-PLAN.md`, не дублировать историю в обоих.
- Коммиты — только по просьбе пользователя.
- По одному функциональному пункту → сборка → проверка на плате → следующий.
- После успешной сборки раскатывать на плату сразу, без отдельного вопроса.
- Останавливать только свои процессы на Mac и плате.
- Сборки последовательно, во foreground, стадиями <600 с; не запускать `all`.
- Сохранять лицензии и уведомления авторов; см. `docs/PROVENANCE.md`.

## Сборка

```sh
track-a/run.sh image
track-a/run.sh liquid
track-a/run.sh deps
track-a/run.sh gui
track-a/make-artifacts.sh
```

Кэш-тома: `ox-sbc-deps`, `ox-sbc-build`, `ox-sbc-ccache`.
Артефакты: `track-a/out/`. Флаги: `SBC_BUILD=ON`, `HW_BACKEND=rtlsdr`,
armhf Cortex-A7 NEON. Историческое имя бинарника — `x6100_gui`.

## Плата

`root@192.168.1.201` (`earth.local`), текущий пароль `123`.
SSH без PTY через `SSH_ASKPASS` — пример в разделе 5 руководства сборки.
Передача бинарника через stdin SSH — без `< /dev/null`.
Перед подменой `/usr/local/bin/x6100_gui` остановить `x6100-gui.service`,
после — запустить и проверить журнал и контрольную сумму.

Библиотеки: `/usr/local/lib/{libliquid,libft8}.so`; ресурсы:
`/usr/share/x6100/`; рабочая БД: `/mnt/data/params.db` (есть Python sqlite3).
Runtime PulseAudio: `/run/x6100-pulse`.
Сервисы: `x6100-gui`, `x6100-pulseaudio`, `x6100-pulse-watch.timer`.
Не трогать пользовательский PulseAudio `sa`.

## Диагностика

`systemctl is-active x6100-gui`; `journalctl -u x6100-gui -n 50 --no-pager`.
«Text file busy» — сервис не остановлен. Зависший кадр при живом GUI —
проверить `screen_off_always=0`. USB-wedge, звук, экран и перенос файлов —
разделы 5–10 `docs/BUILD-AND-DEPLOY.md`.
