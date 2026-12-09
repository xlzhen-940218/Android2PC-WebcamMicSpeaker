ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))

.PHONY: all clean

all:
	$(MAKE) -C $(ROOT)/camera
	$(MAKE) -C $(ROOT)/audio
	$(MAKE) -C $(ROOT)/camera-feeder
	rm -rf $(ROOT)/build
	mkdir -p $(ROOT)/build
	cp -R $(ROOT)/camera/build/AndroidPhoneCamera.plugin $(ROOT)/build/
	cp -R $(ROOT)/audio/build/AndroidPhoneAudio.driver $(ROOT)/build/
	cp $(ROOT)/camera-feeder/build/lwmmic-camera-feeder $(ROOT)/build/

clean:
	-$(MAKE) -C $(ROOT)/camera clean
	-$(MAKE) -C $(ROOT)/audio clean
	-$(MAKE) -C $(ROOT)/camera-feeder clean
	rm -rf $(ROOT)/build
