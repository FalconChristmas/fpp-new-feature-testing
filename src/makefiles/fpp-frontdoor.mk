# fpp-frontdoor: the web front door, in place of Apache (FPP 11).
#
# It links none of the player -- no libfpp, no output plugins, no GStreamer --
# so a player whose fppd is stopped, wedged or crashing still has its UI.  Its
# objects include nothing from the rest of src/ either, so they are built
# without the PCH (and its flags) and do not wait for it.

OBJECTS_fpp-frontdoor = \
	frontdoor/Bcrypt.o \
	frontdoor/Compress.o \
	frontdoor/Desktop.o \
	frontdoor/FrontDoor.o \
	frontdoor/HostStatus.o \
	frontdoor/Relay.o \
	frontdoor/Policy.o \
	frontdoor/Proxy.o \
	frontdoor/Supervisor.o \
	frontdoor/Upstream.o \
	frontdoor/WsProxy.o

LIBS_fpp-frontdoor = -ldrogon -ltrantor -ljsoncpp -lz -lpthread $(LIBS_fpp-frontdoor-crypt)

# The UI password's bcrypt and DES hashes (crypt_r); macOS has crypt() in libc,
# for DES, and Bcrypt.cpp.
ifneq ($(shell uname -s),Darwin)
LIBS_fpp-frontdoor-crypt = -lcrypt
endif

TARGETS += fpp-frontdoor
OBJECTS_ALL += $(OBJECTS_fpp-frontdoor)

frontdoor/%.o: frontdoor/%.cpp $(wildcard frontdoor/*.h) Makefile makefiles/fpp-frontdoor.mk
	$(CCACHE) $(CXXCOMPILER) $(filter-out $(PCH_CFLAGS),$(CFLAGS)) $(DEPFLAGS) $(CXXFLAGS) -c $(SRCDIR)$< -o $@

fpp-frontdoor: $(OBJECTS_fpp-frontdoor)
	$(CCACHE) $(CC) $(OBJECTS_fpp-frontdoor) $(LIBS_fpp-frontdoor) $(LDFLAGS) -o $@
