#!/bin/sh
# Трек А: из уже собранного track-a/out/x6100_gui сделать 4 артефакта для платы.
#   track-a/make-artifacts.sh
#     -> track-a/out/x6100_gui.stripped   (ELF ARM, ~13 МБ — на плату)
#     -> track-a/out/libliquid.so         (из тома ox-sbc-deps)
#     -> track-a/out/libft8.so            (из тома ox-sbc-deps)
#     -> track-a/out/x6100-share.tar.gz   (данные GUI: шрифты, иконки, i18n,
#                                          params.default.db, cty.dat, images)
#
# Требует: Docker с образом ox-sbc-cross и томом ox-sbc-deps (появляются после
# `track-a/run.sh gui`), а также собранный track-a/out/x6100_gui.
# На хосте нужен sqlite3 (в macOS есть из коробки) — из него собирается
# params.default.db.
#
# Переопределить каталог вывода:  OUT=/путь track-a/make-artifacts.sh
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(dirname "$HERE")
REPO=$ROOT
OUT=${OUT:-$HERE/out}
IMAGE=ox-sbc-cross
mkdir -p "$OUT"

[ -f "$OUT/x6100_gui" ] || {
    echo "нет $OUT/x6100_gui — сначала собери: track-a/run.sh gui" >&2
    exit 1
}
command -v sqlite3 >/dev/null 2>&1 || {
    echo "нет sqlite3 в PATH (нужен для params.default.db)" >&2
    exit 1
}

echo "== 1/3  strip: x6100_gui -> x6100_gui.stripped =="
docker run --rm -v "$OUT":/out "$IMAGE" \
    sh -c 'arm-linux-gnueabihf-strip -o /out/x6100_gui.stripped /out/x6100_gui'

echo "== 2/3  библиотеки из тома ox-sbc-deps =="
docker run --rm -v ox-sbc-deps:/cache -v "$OUT":/out "$IMAGE" \
    sh -c 'cp -L /cache/libliquid.so /out/libliquid.so && cp -L /cache/libft8.so /out/libft8.so'

echo "== 3/3  x6100-share.tar.gz (данные GUI) =="
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
DEST=$STAGE/usr/share/x6100
mkdir -p "$DEST"
# rootfs-оверлей платы радиоблока (fonts/icons/broadcast.csv/field/sstv/...) — как в
# образе радио, но без base_releases.txt/update.pub (те — для X6200, на SBC не нужны)
cp -R "$REPO/rootfs/usr/share/x6100/." "$DEST/"
rm -f "$DEST/base_releases.txt" "$DEST/update.pub"
# images (panel.bin), cty.dat (таблица FT8/FT4), языки из po/LINGUAS
cp -R "$REPO/images" "$DEST/"
cp "$REPO/third-party/cty/cty.dat" "$DEST/"
mkdir -p "$DEST/i18n"
for lang in $(grep -v '^#' "$REPO/po/LINGUAS"); do
    cp "$REPO/po/$lang.po" "$DEST/i18n/"
done
# дефолтная БД настроек: params.sql (version=1; при старте GUI доиграет миграции)
sqlite3 "$DEST/params.default.db" < "$REPO/sql/params.sql"
# Лицензии приложения, встроенных библиотек и ресурсов сохраняем и на плате.
mkdir -p "$DEST/licenses"
cp "$REPO/LICENSE" "$DEST/licenses/X6RX-LICENSE"
cp "$REPO/docs/PROVENANCE.md" "$DEST/licenses/PROVENANCE.md"
(
    cd "$REPO"
    find src lvgl lv_drivers third-party assets themes -type f \
        \( -iname '*license*' -o -iname '*licence*' -o -iname '*copying*' -o -iname '*copyright*' \) \
        -exec sh -c '
            dest=$1
            shift
            for file do
                mkdir -p "$dest/$(dirname "$file")"
                cp "$file" "$dest/$file"
            done
        ' sh "$DEST/licenses" {} +
)
# пути в тарболе — usr/share/x6100/… (prepare-m2-zero.sh распаковывает корнем /)
( cd "$STAGE" && tar -czf "$OUT/x6100-share.tar.gz" usr )

echo
echo "== готово: $OUT =="
ls -lh "$OUT/x6100_gui.stripped" "$OUT/libliquid.so" "$OUT/libft8.so" "$OUT/x6100-share.tar.gz"
echo
if command -v md5 >/dev/null 2>&1; then md5 "$OUT/libliquid.so" "$OUT/libft8.so"; \
else md5sum "$OUT/libliquid.so" "$OUT/libft8.so"; fi
