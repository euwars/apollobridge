PROJECT      := ApolloDriver.xcodeproj
SCHEME       := ApolloInstaller
CONFIG       := Debug
DERIVED_DATA := build
APP          := $(DERIVED_DATA)/Build/Products/$(CONFIG)/ApolloInstaller.app
APP_BIN      := $(APP)/Contents/MacOS/ApolloInstaller

.PHONY: gen build install uninstall clean

gen:
	xcodegen generate

build: gen
	xcodebuild \
		-project $(PROJECT) \
		-scheme $(SCHEME) \
		-configuration $(CONFIG) \
		-derivedDataPath $(DERIVED_DATA) \
		build

install: build
	$(APP_BIN)

uninstall: build
	$(APP_BIN) deactivate

clean:
	rm -rf $(DERIVED_DATA) $(PROJECT)
