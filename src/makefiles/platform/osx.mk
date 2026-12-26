# MacOSX
ifeq '$(ARCH)' 'OSX'

CHIP := $(shell uname -p 2> /dev/null)
ifneq ($(FPP_MACOS_DEPS),)
# FPP.app's own libraries (SD/macOS-App/build-deps.sh) in place of Homebrew's;
# SD/macOS-App/make-fpp.sh sets this, with pkg-config and the target to match.
HOMEBREW=$(FPP_MACOS_DEPS)
else ifeq '$(CHIP)' 'arm'
HOMEBREW=/opt/homebrew
else
HOMEBREW=/usr/local
endif


CFLAGS += -DPLATFORM_OSX  -I$(HOMEBREW)/include -Wswitch
LDFLAGS += -L.  -L$(HOMEBREW)/lib
# An fpp-dependencies bundle: GStreamer and the libraries that come with it
# (OpenSSL, curl, TagLib, zlib) are in its framework.  Its libraries are
# named @rpath/<name>, so the programs get rpaths to run from the tree;
# FPP.app replaces them with its own (SD/macOS-App/bundle_macho.py).
ifneq ($(wildcard $(FPP_MACOS_DEPS)/GStreamer.framework),)
FPP_DEPS_GST=$(FPP_MACOS_DEPS)/GStreamer.framework/Versions/1.0
CFLAGS += -I$(FPP_DEPS_GST)/include
LDFLAGS += -L$(FPP_DEPS_GST)/lib -Wl,-rpath,$(FPP_MACOS_DEPS)/lib -Wl,-rpath,$(FPP_DEPS_GST)/lib
endif
# Room in every binary to rewrite its library paths: FPP.app
# (SD/macOS-App/build-app.sh) points them inside the app.
LDFLAGS += -Wl,-headerpad_max_install_names

MAGICK_INCLUDE_PATH=-I$(HOMEBREW)/include/GraphicsMagick

OBJECTS_fpp_so += MacOSUtils.o MacOSApp.o MacOSCrash.o
OBJECTS_fpp_so += mediaoutput/DesktopAudioGroups.o mediaoutput/DesktopAudioMixer.o mediaoutput/DesktopLiveAudio.o mediaoutput/DesktopLiveInput.o mediaoutput/DesktopOpus.o mediaoutput/DesktopOutputStream.o mediaoutput/DesktopPacedDevice.o mediaoutput/DesktopResampler.o mediaoutput/DesktopVban.o mediaoutput/CoreAudioDevice.o

# Line tables, for the symbols build-app.sh keeps beside the app.  They stay in
# the object files: the programs hold only where to find them.
OPTIMIZE_FLAGS += -gline-tables-only
LIBS_fpp_so+=-framework CoreAudio -framework AVFoundation -framework Cocoa -framework QuartzCore -framework ApplicationServices

# MacOSApp.mm and CoreAudioDevice.mm are Objective-C++. They include no FPP
# headers that need the C++ precompiled header, so it never comes into them.
%.o: %.mm Makefile makefiles/*.mk makefiles/platform/*.mk
	$(CCACHE) $(CXXCOMPILER) $(CFLAGS) $(DEPFLAGS) $(CXXFLAGS) -x objective-c++ -fobjc-arc -c $(SRCDIR)$< -o $@

# The video window hands its view to glimagesink through GstVideoOverlay,
# which lives in gstreamer-video (see GStreamerOut.cpp's macOS display path).
ifeq ($(HAVE_GSTREAMER),1)
GSTREAMER_VIDEO_LIBS := $(shell pkg-config --libs gstreamer-video-1.0)
LIBS_fpp_so += $(GSTREAMER_VIDEO_LIBS)
endif

# libfpp references a handful of symbols provided by the fppd executable (e.g.
# runMainFPPDLoop, the main-loop flag the HTTP API toggles to request shutdown).
# On Linux a shared library binds those at load time; macOS's two-level
# namespace requires them resolved at link time, so allow them to be looked up
# dynamically -- fppd exports them and dyld binds them when libfpp is loaded.
LDFLAGS_fpp_so += -undefined dynamic_lookup

SHLIB_EXT=dylib

ifneq ($(wildcard $(HOMEBREW)/bin/ccache),)
	CCACHE = ccache
endif


endif
