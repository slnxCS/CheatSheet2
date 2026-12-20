#!/bin/bash
# Генерация src/fonts/font_N.c (lv_font_cyr_N) из DejaVuSans + Font Awesome.
# Раньше команда жила только в комментарии Opts шапки сгенерированного файла —
# здесь она восстановлена и расширена (латиница-1, типографика, стрелки,
# математика, таблицы, греческий, superscript'ы, больше иконок FA).
set -e
cd "$(dirname "$0")/.."

DV=/usr/share/fonts/TTF/DejaVuSans.ttf
FA=/usr/share/fonts/awesome-terminal-fonts/fontawesome-regular.ttf

# DejaVu: ASCII, Latin-1 (×÷±°·«»№-см. также отдельно), кириллица,
# типографика, стрелки, валюты, математика, box-drawing (таблицы ИИ),
# звёзды/галочки, греческий (формулы), нижние/верхние индексы
DEVA="0x20-0x7E,0xA0-0xFF,0x400-0x45F,0x2010-0x2015,0x2018-0x201D,0x2020-0x2022,0x2026,0x2030-0x203A,0x2116,0x2190-0x2193,0x20AC,0x20BD,0x2202,0x2211,0x2212,0x221A,0x221E,0x2248,0x2260,0x2264-0x2265,0x2500-0x257F,0x2605-0x2606,0x2713-0x2718,0x391-0x3A9,0x3B1-0x3C9,0x2070-0x209F"

# Font Awesome: 18 исходных глифов + недостающие LV_SYMBOL_* (upload,
# envelope, file) + карандаш (f040) — LV_SYMBOL_EDIT (f304, FA5) в TTF нет,
# в lv_conf.h он переопределён на f040.
# 0xF011 (fa-power-off) добавлен — иконка питания для приложения «Выключить»
# (LV_SYMBOL_POWER). Без него glyph отрисовывался бы квадратом □.
FAA="0xF001,0xF008,0xF00C,0xF00D,0xF011,0xF013,0xF015,0xF021,0xF03E,0xF040,0xF04B,0xF053,0xF054,0xF071,0xF077,0xF078,0xF079,0xF07B,0xF093,0xF0E0,0xF158,0xF15B,0xF1EB"

SIZES="${@:-10 12 14 20 24 28}"
for s in $SIZES; do
  echo "== font_$s =="
  npx --yes lv_font_conv \
    --font "$DV" -r "$DEVA" \
    --font "$FA" -r "$FAA" \
    --size "$s" --format lvgl --bpp 4 --no-compress \
    -o "src/fonts/font_$s.c" --lv-font-name "lv_font_cyr_$s"
done
echo "OK"
