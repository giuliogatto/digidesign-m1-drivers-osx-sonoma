SDK := $(shell xcrun --sdk macosx --show-sdk-path)
CC := xcrun --sdk macosx clang
CFLAGS := -Wall -Wextra -O2 -mmacosx-version-min=13.0 -isysroot $(SDK)
OBJCFLAGS := $(CFLAGS) -fobjc-arc
FRAMEWORKS := -framework Foundation -framework IOKit -framework IOUSBHost -framework CoreAudio -framework CoreFoundation
BUILD := build

.PHONY: all clean test install install-user

all: $(BUILD)/Mbox1.driver $(BUILD)/mboxctl

$(BUILD)/Mbox1.driver: $(BUILD)/MboxPlugIn.o $(BUILD)/MboxUSB.o $(BUILD)/MboxRing.o $(BUILD)/MboxFormat.o $(BUILD)/MboxLog.o driver/Info.plist
	mkdir -p $(BUILD)/Mbox1.driver/Contents/MacOS
	$(CC) -bundle -o $(BUILD)/Mbox1.driver/Contents/MacOS/Mbox1 \
		$(BUILD)/MboxPlugIn.o $(BUILD)/MboxUSB.o $(BUILD)/MboxRing.o $(BUILD)/MboxFormat.o $(BUILD)/MboxLog.o \
		$(OBJCFLAGS) $(FRAMEWORKS)
	cp driver/Info.plist $(BUILD)/Mbox1.driver/Contents/Info.plist
	codesign --force --sign - $(BUILD)/Mbox1.driver

$(BUILD)/mboxctl: $(BUILD)/mboxctl.o $(BUILD)/MboxUSB.o $(BUILD)/MboxRing.o $(BUILD)/MboxFormat.o $(BUILD)/MboxLog.o
	$(CC) -o $@ $(BUILD)/mboxctl.o $(BUILD)/MboxUSB.o $(BUILD)/MboxRing.o $(BUILD)/MboxFormat.o $(BUILD)/MboxLog.o \
		$(OBJCFLAGS) $(FRAMEWORKS)

$(BUILD)/test_mbox: $(BUILD)/test_mbox.o $(BUILD)/MboxRing.o $(BUILD)/MboxFormat.o
	$(CC) -o $@ $(BUILD)/test_mbox.o $(BUILD)/MboxRing.o $(BUILD)/MboxFormat.o $(CFLAGS)

$(BUILD)/%.o: src/%.c
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: src/%.m
	mkdir -p $(BUILD)
	$(CC) $(OBJCFLAGS) -c $< -o $@

test: $(BUILD)/test_mbox
	$(BUILD)/test_mbox

install: all
	./scripts/install.sh

install-user: all
	./scripts/install-user.sh

clean:
	rm -rf $(BUILD)
