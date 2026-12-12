# Front end to the CMake build, the same commands as the kernel drivers:
#
#   make                  configure (first time) and build into build/
#   sudo make install     binaries to /usr/local/bin, units to /usr/local/lib/systemd/system
#   sudo make uninstall   remove what install put in place
#   make clean            remove build/
#
# install does not build: run make first, as yourself, so build/ stays yours.
# DESTDIR works as usual, for staging an install into an image.

BUILD := build

# Reload systemd only for a real install on a running system, not into DESTDIR.
RELOAD = @if [ -z "$(DESTDIR)" ] && [ -d /run/systemd/system ]; then systemctl daemon-reload; fi

.PHONY: all install uninstall clean

all: $(BUILD)/build.ninja
	cmake --build --preset default

$(BUILD)/build.ninja: CMakeLists.txt CMakePresets.json
	cmake --preset default

install:
	@test -f $(BUILD)/build.ninja || { echo "nothing built: run make first"; exit 1; }
	cmake --install $(BUILD)
	$(RELOAD)

uninstall:
	@test -f $(BUILD)/install_manifest.txt || { echo "no install_manifest.txt: nothing installed from this build"; exit 1; }
	sed 's|^|$(DESTDIR)|' $(BUILD)/install_manifest.txt | xargs -r rm -fv
	$(RELOAD)

clean:
	rm -rf $(BUILD)
