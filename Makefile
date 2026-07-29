APP  := build/Build/Products/Debug/ApolloInstaller.app
DEXT := $(APP)/Contents/Library/SystemExtensions/com.nazifi.apollodrv.driver.dext
ID   := Apple Development: farzad nazifi (EQW6L9224X)

.PHONY: gen build install uninstall clean verify diag

gen:
	xcodegen generate

build: gen
	xcodebuild -project ApolloDriver.xcodeproj -scheme ApolloInstaller \
		-configuration Debug -derivedDataPath build \
		CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO build
	codesign --force --sign '$(ID)' --entitlements Driver/ApolloDriver.entitlements --timestamp=none $(DEXT)
	codesign --force --sign '$(ID)' --entitlements Installer/ApolloInstaller.entitlements --timestamp=none $(APP)

install: build
	$(APP)/Contents/MacOS/ApolloInstaller

uninstall: build
	$(APP)/Contents/MacOS/ApolloInstaller deactivate

clean:
	rm -rf build ApolloDriver.xcodeproj

verify:
	systemextensionsctl list | grep apollodrv
	ioreg -n 'pci1a00,2' -r -d 2 | head -30

diag:
	mkdir -p build
	swiftc -framework IOKit -o build/apollodiag Tools/apollodiag.swift
	codesign --force --sign '$(ID)' --entitlements Tools/apollodiag.entitlements --timestamp=none build/apollodiag
	build/apollodiag

