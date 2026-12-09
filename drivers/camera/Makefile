# Makefile — CMIOVirtualCam (CoreMediaIO DAL plug-in), no Xcode project needed.
#
# Targets:
#   make            build + ad-hoc sign build/AndroidPhoneCamera.plugin (universal)
#   make install    copy to /Library/CoreMediaIO/Plug-Ins/DAL  (needs sudo/admin)
#   make uninstall  remove installed copy                      (needs sudo/admin)
#   make probe      build + run the CMIO device lister from ../tools
#   make clean
#
# The plug-in is loaded into *client* processes (QuickTime, Zoom, ...) at
# CMIOInitialize() time by CoreMediaIO.framework, from
# /Library/CoreMediaIO/Plug-Ins/DAL, or from the directory named by the
# CMIO_DAL_Extra_PlugIn_Directory environment variable (testing only).

PLUGIN_NAME    := AndroidPhoneCamera
BUNDLE         := build/$(PLUGIN_NAME).plugin
BINARY         := $(BUNDLE)/Contents/MacOS/$(PLUGIN_NAME)
SOURCES        := $(wildcard src/*.mm)
HEADERS        := $(wildcard src/*.h)
ARCHS          := arm64 x86_64
MIN_MACOS      := 11.0

CXX            := xcrun clang++
CXXFLAGS       := -fobjc-arc -fblocks -Os -Wall -Wextra \
                  -Wno-unused-parameter -Wno-deprecated-declarations \
                  -mmacosx-version-min=$(MIN_MACOS) \
                  $(addprefix -arch ,$(ARCHS)) \
                  -Isrc
LDFLAGS        := -bundle \
                  -framework Foundation -framework CoreFoundation \
                  -framework CoreMediaIO -framework CoreMedia \
                  -framework CoreVideo -framework CoreGraphics \
                  -framework IOKit

INSTALL_DIR    := /Library/CoreMediaIO/Plug-Ins/DAL
FACTORY_UUID   := 6F4B7C1E-2A3D-4E5F-9A0B-1C2D3E4F5A6B

.PHONY: all clean sign install uninstall probe verify test-shm load-check

all: $(BINARY) sign

$(BINARY): $(SOURCES) $(HEADERS) Info.plist
	@mkdir -p $(BUNDLE)/Contents/MacOS
	cp Info.plist $(BUNDLE)/Contents/Info.plist
	$(CXX) $(CXXFLAGS) $(SOURCES) $(LDFLAGS) -o $(BINARY)
	@echo "built: $(BUNDLE)"

sign: $(BINARY)
	codesign --force --sign - --timestamp=none $(BUNDLE)
	codesign --verify --verbose=2 $(BUNDLE)

install: all
	@echo "Installing to $(INSTALL_DIR) (requires admin; run with sudo yourself)"
	sudo mkdir -p $(INSTALL_DIR)
	sudo rm -rf $(INSTALL_DIR)/$(PLUGIN_NAME).plugin
	sudo cp -R $(BUNDLE) $(INSTALL_DIR)/
	@echo "IMPORTANT: restart the camera stack or reboot:  sudo killall cameracaptured"

uninstall:
	sudo rm -rf $(INSTALL_DIR)/$(PLUGIN_NAME).plugin
	@echo "restart cameracaptured afterwards:  sudo killall cameracaptured"

probe:
	$(MAKE) -C ../tools cmio_probe

# Load the bundle exactly like CoreMediaIO does (CFPlugIn) and exercise the
# CMIOHardwarePlugInInterface.  This works even when third-party DAL plug-ins
# are disabled system-wide.
load-check: all
	./tools/cfplugin_harness $(abspath $(BUNDLE)) $(FACTORY_UUID)

# Test-only extra plug-in directory (CMIO_DAL_Extra_PlugIn_Directory).  Note:
# on macOS 14.1+ this is consulted only when legacy camera plug-ins are enabled
# with the Recovery system-override; otherwise the device list stays empty.
verify: all
	CMIO_DAL_Extra_PlugIn_Directory=$(abspath build) ./tools/cmio_probe -v

# Frames from the live host segment (or black frames when the host is absent).
test-shm:
	$(MAKE) -C tests

clean:
	rm -rf build
