SDK := $(shell xcrun --show-sdk-path)
CLANG := $(shell xcrun -f clang)
APP := build/CameraProbe.app

all: $(APP)

$(APP): src/main.m Info.plist
	@mkdir -p $(APP)/Contents/MacOS
	cp Info.plist $(APP)/Contents/Info.plist
	$(CLANG) -O2 -fobjc-arc -fblocks -isysroot $(SDK) -mmacosx-version-min=13.0 \
		-framework AppKit -framework AVFoundation -framework CoreMedia -framework CoreVideo \
		-o $(APP)/Contents/MacOS/CameraProbe src/main.m
	codesign --force --sign - --timestamp=none $(APP)

clean:
	rm -rf build
