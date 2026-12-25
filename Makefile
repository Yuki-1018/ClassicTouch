export ARCHS = arm64
export TARGET = iphone:clang:16.5:15.0

INSTALL_TARGET_PROCESSES = ClassicTouch

include $(THEOS)/makefiles/common.mk

APPLICATION_NAME = ClassicTouch

SYSROOT = build/sysroot

ClassicTouch_FILES = \
	src/main.m \
	src/AppDelegate.m \
	src/MainViewController.m \
	src/SettingsViewController.m \
	src/EmulatorViewController.m \
	src/IPSWDownloader.m \
	src/ios_audio_bridge.m \
	src/ios_metal_view.m \
	src/FrameMailbox.cpp \
	src/AndroidMetalView.mm \
	src/adb/Protocol.cpp \
	src/adb/RSAPublicKey.cpp \
	src/adb/Client.cpp \
	src/adb/ADBKey.mm \
	src/adb/ADBClient.mm \
	src/ios_motion_manager.m \
	src/ios_network_proxy.mm \
	src/ios_usb_mux.mm \
	src/ios_ipa_installer.mm \
	src/ios_guest_tools.m \
	src/ios_jit_helper.c \
	src/ios_winrt_qcow2.c \
	src/ios5s_bridge.mm \
	src/henge-brk.S

ClassicTouch_CFLAGS = \
	-O3 -mcpu=apple-a9 \
	-std=c++20 \
	-fobjc-arc \
	-Wno-deprecated-declarations \
	-Isrc \
	-Isrc/adb \
	-I$(SYSROOT)/include \
	-Irefs/LightTouch/Portable/include \
	-Irefs/LightTouch/Portable/network

ClassicTouch_LDFLAGS = \
	-L$(SYSROOT)/lib \
	-lfirmwarekit \
	-llighttouch \
	-lslirp \
	-lglib-2.0 \
	-lintl \
	-lpcre2-8 \
	-lffi \
	-lssl \
	-lcrypto \
	-lpixman-1 \
	-lz \
	-lresolv \
	-liconv \
	-lc++

ClassicTouch_FRAMEWORKS = \
	UIKit \
	CoreGraphics \
	Foundation \
	CoreFoundation \
	Metal \
	MetalKit \
	IOSurface \
	QuartzCore \
	AudioToolbox \
	CoreAudio \
	AVFoundation \
	CoreMotion \
	UniformTypeIdentifiers \
	Security \
	SystemConfiguration \
	UserNotifications

ClassicTouch_CODESIGN_FLAGS = -Sentitlements.plist
ClassicTouch_BUNDLE_NAME = ClassicTouch
ClassicTouch_INSTALL_PATH = /Applications
ClassicTouch_BUNDLE_RESOURCES = \
	Info.plist \
	Resources/firmware-catalog.json \
	Resources/ios5s-catalog.json \
	Resources/guest-tools \
	Resources/Settings.bundle \
	Resources/LICENSE.txt \
	$(wildcard Resources/*.lproj) \
	$(wildcard Resources/AppIcons/*.png)

include $(THEOS_MAKE_PATH)/application.mk

after-all::
	@bash scripts/package_app.sh
