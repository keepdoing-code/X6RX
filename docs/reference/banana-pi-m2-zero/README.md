# Banana Pi M2 Zero (BPI-M2 Zero)

Компактный одноплатный компьютер форм-фактора Raspberry Pi Zero W. Источник —
официальная документация [docs.banana-pi.org](https://docs.banana-pi.org/en/BPI-M2_Zero/BananaPi_BPI-M2_Zero).

## Фотографии

| Файл | Что показано |
| --- | --- |
| `images/banana-pi-m2-zero-board.jpg` | Общий вид платы |
| `images/banana-pi-m2-zero-interface.jpg` | Схема расположения интерфейсов |
| `images/banana-pi-m2-zero-product.png` | Товарное фото |

![Общий вид](images/banana-pi-m2-zero-board.jpg)

![Интерфейсы](images/banana-pi-m2-zero-interface.jpg)

## Размеры и масса

| Параметр | Значение |
| --- | --- |
| Габариты | **65 × 30 мм** |
| Масса | 15 г |
| Крепёжные отверстия | 4 × M2.5, межцентровое расстояние ≈ 58 × 23 мм |
| Совместимость | полностью соответствует Raspberry Pi Zero W (65 × 30 мм) |

> ⚠️ В некоторых источниках (страница Getting Started на docs.banana-pi.org,
> даташит joy-it) указано «60 × 30 мм» — это опечатка. Верное значение —
> 65 × 30 мм, оно же повторяется на странице продукта в вики.
>
> Не путать с **BPI-P2 Zero** — это 65 × 52,5 мм, 30 г.

## Аппаратные характеристики

| Параметр | Значение |
| --- | --- |
| CPU | Allwinner H3/H2+, 4 × Cortex-A7 (H265/HEVC 1080p) |
| GPU | Mali400MP2 @600 МГц, OpenGL ES 2.0 |
| ОЗУ | 512 МБ DDR3 (общая с GPU) |
| Накопитель | microSD (TF, до 64 ГБ) |
| Wi-Fi / BT | AP6212/K016 (опции AP6181, AP6335); у K016 нет 5 ГГц |
| Видеовыход | mini HDMI 1.4, 1080p@30fps |
| Видеовход | CSI (24-pin FPC, камера) |
| Аудио | через mini HDMI |
| Питание | micro-USB, 5 В / 2 А |
| USB | 1 × USB 2.0 OTG |
| Кнопки | Power, Reset |
| Низкоуровневые | 40-pin GPIO (совместим с Raspberry Pi 3) |
| UART | отладочный, 3-pin (TX/RX/GND, TTL 3,3 В) |
| Индикация | LED питания и статуса |
| ОС | Linux, Android |

## Источники

- Официальная документация: <https://docs.banana-pi.org/en/BPI-M2_Zero/BananaPi_BPI-M2_Zero>
- Распиновка GPIO и схема: <https://wiki.banana-pi.org/Banana_Pi_BPI-M2_ZERO>
- Галерея фото продукта: <https://docs.banana-pi.org/en/BPI-M2_Zero/Photo_BPI-M2_Zero>
- DXF-чертёж (для корпуса/креплений): <https://drive.google.com/file/d/0B4PAo2nW2KfnZGcycVk2bWhmWjA/view>
