# Builds the overlay and the sysmodule, then lays them out as an SD card tree in dist/.
PROGRAM_ID := 420000000000A0D1
DIST       := dist

.PHONY: all overlay sysmodule dist clean

all: dist

overlay:
	$(MAKE) -C overlay

sysmodule:
	$(MAKE) -C sysmodule

dist: overlay sysmodule
	rm -rf $(DIST)
	mkdir -p $(DIST)/switch/.overlays $(DIST)/atmosphere/contents/$(PROGRAM_ID)/flags
	cp overlay/AudioRoute.ovl $(DIST)/switch/.overlays/
	cp sysmodule/AudioRoute-sys.nsp $(DIST)/atmosphere/contents/$(PROGRAM_ID)/exefs.nsp
	cp sysmodule/res/toolbox.json $(DIST)/atmosphere/contents/$(PROGRAM_ID)/
	touch $(DIST)/atmosphere/contents/$(PROGRAM_ID)/flags/boot2.flag
	cd $(DIST) && zip -qr ../AudioRoute.zip .
	@echo "SD card layout ready in $(DIST)/ and AudioRoute.zip"

clean:
	$(MAKE) -C overlay clean
	$(MAKE) -C sysmodule clean
	rm -rf $(DIST) AudioRoute.zip
