# Armbian build extension: kernel options the OPiZ13 needs on top of Armbian's
# sunxi64 config. Enabled from config-opiz13.conf, or with
# ENABLE_EXTENSIONS=opiz13-kernel on the compile.sh command line.

function custom_kernel_config__opiz13() {
	# SSD130x/SH1106 OLED over SPI: the face board's 1.3" display on SPI1 CS1.
	# Armbian ships the ssd130x core and the I2C transport, not the SPI one.
	opts_m+=("DRM_SSD130X_SPI")
}
