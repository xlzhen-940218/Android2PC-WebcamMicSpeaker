# AndroidPhoneAudio.driver -- the shipping HAL plug-in bundle.
#
#   make            build + ad-hoc sign  build/AndroidPhoneAudio.driver
#   make verify     lint the plist, verify the signature, list exports
#   make test       build and run the in-process driver harness (no admin)
#   make install    print the exact admin commands (does not run them)
#   make clean
#
# Plain clang, no Xcode project, no entitlements, no provisioning profile.

ROOT      := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
HERE      := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
OUT       := $(HERE)/build
BUNDLE    := $(OUT)/AndroidPhoneAudio.driver
EXE       := $(BUNDLE)/Contents/MacOS/AndroidPhoneAudio
TEST_SRC  := $(ROOT)/research/hal/test/driver_test.c

# Identity handed to the shared test harness
TEST_DEFS := -DFACTORY_SYM='"AndroidPhoneAudio_Create"' \
             -DEXEC_NAME='"AndroidPhoneAudio"' \
             -DMIC_UID_STR='"AndroidPhoneMic_UID"' \
             -DSPK_UID_STR='"AndroidPhoneSpeaker_UID"' \
             -DMIC_NAME_STR='"Android Phone Microphone"' \
             -DSPK_NAME_STR='"Android Phone Speaker"' \
             -DMIC_SHM_STR='"/lwmmic.mic"' \
             -DSPK_SHM_STR='"/lwmmic.speaker"'

SDK       := $(shell xcrun --show-sdk-path)
CLANG     := $(shell xcrun -f clang)
MIN_MACOS := 12.0
ARCHS     ?= arm64

ifeq ($(DEBUG),1)
  OPT   := -O0 -g -DDEBUG=1
  STRIP :=
else
  OPT   := -O2 -g -DDEBUG=0
  STRIP := -Wl,-x
endif

CFLAGS  := -std=gnu11 $(OPT) -fno-common -fvisibility=default \
           -mmacosx-version-min=$(MIN_MACOS) -isysroot $(SDK) \
           -Wall -Wextra -Wno-unused-parameter \
           $(foreach a,$(ARCHS),-arch $(a))
LDFLAGS := -bundle -mmacosx-version-min=$(MIN_MACOS) -isysroot $(SDK) \
           $(foreach a,$(ARCHS),-arch $(a)) \
           -framework CoreAudio -framework CoreFoundation $(STRIP)

.PHONY: all verify test install clean

all: $(EXE) $(BUNDLE)/Contents/Info.plist
	@codesign --force --sign - --timestamp=none "$(BUNDLE)"
	@echo "==> built $(BUNDLE)"

$(EXE): $(HERE)/AndroidPhoneAudio.c $(HERE)/A2PCRing.h
	@mkdir -p "$(dir $(EXE))"
	$(CLANG) $(CFLAGS) -c "$(HERE)/AndroidPhoneAudio.c" -o "$(OUT)/AndroidPhoneAudio.o"
	$(CLANG) $(LDFLAGS) "$(OUT)/AndroidPhoneAudio.o" -o "$(EXE)"

$(BUNDLE)/Contents/Info.plist: $(HERE)/Info.plist
	@mkdir -p "$(dir $@)"
	@plutil -lint "$(HERE)/Info.plist" > /dev/null
	@cp "$(HERE)/Info.plist" "$@"

verify: all
	@plutil -lint "$(BUNDLE)/Contents/Info.plist"
	@codesign --verify --strict --verbose=2 "$(BUNDLE)"
	@codesign -dvv "$(BUNDLE)" 2>&1 | sed -n '1,10p'
	@lipo -info "$(EXE)"
	@nm -gU "$(EXE)" | grep AndroidPhoneAudio_Create

test: all
	@mkdir -p "$(OUT)"
	$(CLANG) -std=gnu11 -O0 -g -mmacosx-version-min=$(MIN_MACOS) -isysroot $(SDK) \
	    -arch arm64 -I"$(HERE)" $(TEST_DEFS) "$(TEST_SRC)" -o "$(OUT)/driver_test" \
	    -framework CoreAudio -framework CoreFoundation
	"$(OUT)/driver_test" "$(BUNDLE)"

install:
	@echo "Run these yourself, they need admin:"
	@echo '  sudo cp -R "$(BUNDLE)" /Library/Audio/Plug-Ins/HAL/'
	@echo '  sudo killall coreaudiod'

clean:
	rm -rf "$(OUT)"
