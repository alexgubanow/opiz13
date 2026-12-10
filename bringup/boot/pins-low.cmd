# OPiZ13: drive every face board control line low as early as U-Boot allows.
# Paste at the TOP of /boot/boot.cmd, then rebuild boot.scr (see README).
# fans and buzzers off; 595 MR# low (shift register cleared, LEDs quiet);
# latch low; OLED held in reset with DC low.
# The face board 3V3 rail goes ON, not off: SPI1, I2C3 and UART5 idle high
# into parts on that rail, so with the buck off they back-power it to a
# half-on state. Keep it on and switch devices off individually.
echo "opiz13: face board control lines low"
gpio clear PC5
gpio clear PC11
gpio clear PC10
gpio clear PC7
gpio set PC9
gpio clear PC6
gpio clear PC15
gpio clear PC8
gpio clear PC14
