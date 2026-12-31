VERSION := 1.0.0
NAME    := ScufValorDriver
PREFIX  ?= /usr/local

SDK       := $(shell xcrun --show-sdk-path)
KEXT      := build/$(NAME).kext
TOOL      := build/scuf
INSTALLED := /Library/Extensions/$(NAME).kext

ARCH  := -arch x86_64 -target x86_64-apple-macosx10.15
FLAGS := $(ARCH) -isysroot $(SDK) -mkernel -DKERNEL -DAPPLE -DNeXT \
	-I$(SDK)/System/Library/Frameworks/Kernel.framework/Headers
# __has_include is disabled to keep DriverKit headers out of the kext
CXXFLAGS := $(FLAGS) -std=c++17 -fapple-kext -fno-exceptions -fno-rtti \
	-fno-stack-protector -fno-c++-static-destructors \
	-Wno-deprecated-declarations -Wno-cpp -Wno-inconsistent-missing-override \
	-Wno-builtin-macro-redefined '-D__has_include(x)=0'

.PHONY: all test install uninstall clean

all: $(KEXT) $(TOOL)

OBJECTS := build/$(NAME).o build/ScufValorAudio.o

build/%.o: src/%.cpp src/Gip.h src/ScufValorAudio.h
	@mkdir -p build
	clang $(CXXFLAGS) -c $< -o $@

build/kmod_info.o: src/kmod_info.c Makefile
	@mkdir -p build
	clang $(FLAGS) -DKEXT_VERSION='"$(VERSION)"' -c $< -o $@

$(KEXT): $(OBJECTS) build/kmod_info.o src/Info.plist
	rm -rf $@
	mkdir -p $@/Contents/MacOS
	clang -arch x86_64 -isysroot $(SDK) -bundle -nostdlib -Wl,-kext \
		-o $@/Contents/MacOS/$(NAME) \
		$(OBJECTS) -lkmodc++ build/kmod_info.o -lkmod -lcc_kext
	cp src/Info.plist $@/Contents/
	plutil -replace CFBundleVersion -string $(VERSION) $@/Contents/Info.plist
	plutil -replace CFBundleShortVersionString -string $(VERSION) $@/Contents/Info.plist
	codesign -s - -f $@

$(TOOL): tools/scuf.swift
	@mkdir -p build
	swiftc -O $< -o $@

test:
	@mkdir -p build
	clang++ -std=c++17 -Wall -Wextra -fsanitize=address,undefined tests/gip_test.cpp -o build/gip_test
	./build/gip_test

install: all
	rm -rf $(INSTALLED)
	cp -R $(KEXT) $(INSTALLED)
	chown -R root:wheel $(INSTALLED)
	mkdir -p $(PREFIX)/bin
	cp $(TOOL) $(PREFIX)/bin/scuf
	@out=$$(kmutil load -p $(INSTALLED) 2>&1); \
	case "$$out" in \
	""|*"Cannot dynamically load"*) \
		echo "Installed. Restart to load the driver." ;; \
	*"not approved"*) \
		echo "Allow it in System Settings > Privacy & Security, then restart." ;; \
	*) \
		echo "$$out"; exit 1 ;; \
	esac

uninstall:
	rm -rf $(INSTALLED) $(PREFIX)/bin/scuf
	kmutil install --volume-root / --update-all
	@echo "Uninstalled. Restart to unload the driver."

clean:
	rm -rf build
