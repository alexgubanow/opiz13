# Console fonts for the OLED

The 128×64 OLED fits very few characters in Debian's console fonts. These are the
Linux kernel's own small built-in fonts, converted to PSF2 so `setfont` can load
them on any kernel (Armbian's doesn't compile them in).

| File | Glyph | Characters on the OLED | Source (kernel `lib/fonts/`) | Licence |
| --- | --- | --- | --- | --- |
| `opiz13-4x6.psf` | 4×6 | 32 × 10, barely readable on the panel | `font_mini_4x6.c` | public domain |
| `opiz13-6x8.psf` | 6×8 | 21 × 8, the default | `font_6x8.c` | GPL-2.0 |
| `opiz13-6x10.psf` | 6×10 | 21 × 6 | `font_6x10.c` | GPL-2.0 |

Generated from Linux v6.18.64 with `kfont2psf` (MIT):

```sh
g++ -std=c++20 -O2 -o kfont2psf kfont2psf.cpp
./kfont2psf linux/lib/fonts/font_mini_4x6.c 4 6 opiz13-4x6.psf
```

## Use on the box

Try one (resets at reboot):

```sh
sudo setfont -C /dev/tty1 opiz13-6x8.psf
```

Make it permanent with console-setup:

```sh
sudo apt install console-setup
sudo cp opiz13-*.psf /usr/share/consolefonts/
sudo sed -i 's/^FONT=.*//; $a FONT="opiz13-6x8.psf"' /etc/default/console-setup
sudo setupcon
```

That still leaves the kernel's big default font on screen for the first couple of
seconds of boot, until console-setup runs. A udev rule loads the small one the moment
the OLED framebuffer appears:

```sh
sudo cp 90-opiz13-font.rules /etc/udev/rules.d/
```

On our own image the kernel has the 6×8 font built in (`FONT_6x8`, set by
`userpatches/extensions/opiz13-kernel.sh`), and the console can start small from its
first frame:

```sh
sudo nano /boot/armbianEnv.txt    # add fbcon=font:6x8 to extraargs=, or add the line
                                   # extraargs=fbcon=font:6x8 if there is none
```

ASCII maps straight through; the fonts carry no Unicode table, so other characters
show as the kernel's code page 437 glyphs.
