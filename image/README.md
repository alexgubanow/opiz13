# Image

Armbian build configuration for the OPiZ13 SD card image. `userpatches/` here is an
[Armbian build framework](https://github.com/armbian/build) userpatches folder.

| File | What it does |
| --- | --- |
| `userpatches/config-opiz13.conf` | Board (Orange Pi Zero 2), kernel branch `current`, Debian trixie, minimal |
| `userpatches/extensions/opiz13-kernel.sh` | Kernel options on top of Armbian's sunxi64 config: `DRM_SSD130X_SPI=m` (upstream OLED driver, the answer key) and console fonts 4×6, 6×10, 8×8, 8×16 for the OLED (`fbcon=font:MINI4x6`) |

## Build

On an x86-64 or arm64 Linux machine with Docker (the framework runs in a container):

```sh
git clone --depth 1 https://github.com/armbian/build
ln -s ~/opiz13/image/userpatches build/userpatches
cd build
./compile.sh opiz13                              # full image in output/images/
./compile.sh kernel BOARD=orangepizero2 BRANCH=current ENABLE_EXTENSIONS=opiz13-kernel
                                                 # only the kernel packages, in output/debs/
```

To update a running box, copy the `linux-image-current-sunxi64_*.deb` (and the matching
`linux-dtb-` and `linux-headers-` packages) over and `sudo apt install ./linux-*.deb`.

The 4-partition layout, the mode selector and the rest of M3 come later.
