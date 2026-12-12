# Armbian build extension: kernel options the OPiZ13 needs on top of Armbian's
# sunxi64 config. Enabled from config-opiz13.conf, or with
# ENABLE_EXTENSIONS=opiz13-kernel on the compile.sh command line.

function custom_kernel_config__opiz13() {
	# SSD130x/SH1106 OLED over SPI: the face board's 1.3" display on SPI1 CS1.
	# Armbian ships the ssd130x core and the I2C transport, not the SPI one.
	opts_m+=("DRM_SSD130X_SPI")

	# Console fonts for the 128x64 OLED. With fbcon=font:6x8 on the kernel command
	# line the console is small from its first frame, before setfont can run.
	# Choosing fonts by hand drops the two defaults, so keep them listed.
	opts_y+=("FONTS" "FONT_8x8" "FONT_8x16" "FONT_6x8" "FONT_MINI_4x6" "FONT_6x10")
}
