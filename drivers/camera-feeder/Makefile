SDK := $(shell xcrun --show-sdk-path)
CLANG := $(shell xcrun -f clang)
BIN := build/lwmmic-camera-feeder

all: $(BIN)

$(BIN): feeder.m
	@mkdir -p build
	$(CLANG) -O2 -Wall -Wextra -Wno-unused-parameter -fobjc-arc -fblocks \
		-isysroot $(SDK) -mmacosx-version-min=13.0 \
		-framework Foundation -framework CoreFoundation \
		-framework CoreMediaIO -framework CoreMedia -framework CoreVideo \
		-framework Accelerate \
		-o $(BIN) feeder.m
	codesign --force --sign - --timestamp=none $(BIN)

clean:
	rm -rf build
