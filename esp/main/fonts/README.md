Anton is bundled from https://github.com/google/fonts/tree/main/ofl/anton
under the SIL Open Font License; see OFL-Anton.txt. The original TTF is
included for reproducible generation. Only the generated C files enter firmware.

Generate from the repository root with lv_font_conv 1.5.3:

```sh
for size in 16 20 24 28; do
  lv_font_conv --font esp/main/fonts/Anton-Regular.ttf --size "$size" \
    --bpp 4 --format lvgl --range 32-126,160-255 --no-compress \
    --lv-include lvgl.h --lv-font-name "football_anton_$size" \
    -o "esp/main/fonts/football_anton_$size.c"
done
```

Anfield now uses Arial Narrow Bold, generated from the user's installed macOS
font. The proprietary source TTF is not copied into this repository; the Anton
license above applies only to Anton. Anton remains available as the previous
open licensed option and is no longer compiled into the firmware.

Regenerate the active font subsets with lv_font_conv 1.5.3:

```sh
for size in 16 20 22 24; do
  lv_font_conv --font '/System/Library/Fonts/Supplemental/Arial Narrow Bold.ttf' \
    --size "$size" --bpp 4 --format lvgl --range 32-126,160-255 --no-compress \
    --lv-include lvgl.h --lv-font-name "football_arial_narrow_bold_$size" \
    -o "esp/main/fonts/football_arial_narrow_bold_$size.c"
done
```

Anfield uses the largest size that fits both rows, sharing the same size and
vertical center for team names, scores, and clocks, with 10px outer margins.
Other views use the existing Montserrat fonts.
