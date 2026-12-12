# Front end to the CMake build, the same commands as the kernel drivers:
#
#   make                  configure (first time) and build into build/
#   sudo make install     opiz13-bench and opiz13-ccflash to /usr/local/bin
#   sudo make uninstall   remove what install put in place
#   make clean            remove build/
#
# install does not build: run make first, as yourself, so build/ stays yours.

BUILD := build

.PHONY: all install uninstall clean

all: $(BUILD)/build.ninja
	cmake --build --preset default

$(BUILD)/build.ninja: CMakeLists.txt CMakePresets.json
	cmake --preset default

install:
	@test -f $(BUILD)/build.ninja || { echo "nothing built: run make first"; exit 1; }
	cmake --install $(BUILD)

uninstall:
	@test -f $(BUILD)/install_manifest.txt || { echo "no install_manifest.txt: nothing installed from this build"; exit 1; }
	sed 's|^|$(DESTDIR)|' $(BUILD)/install_manifest.txt | xargs -r rm -fv

clean:
	rm -rf $(BUILD)
