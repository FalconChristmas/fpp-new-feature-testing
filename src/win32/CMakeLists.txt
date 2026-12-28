# FPP for Windows (x64), with Visual Studio's compiler.  build-fpp.ps1 in
# SD/Windows-App runs this; to work in Visual Studio itself, open this folder.
# Linux and macOS build with src/Makefile.
#
# A source file added to the makefiles has to be added here too, unless it is
# for hardware Windows doesn't have.

cmake_minimum_required(VERSION 3.25)
# Before project(), which makes it Debug otherwise.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
project(FPP C CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "This is for Visual Studio's x64 compiler")
endif()
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(FATAL_ERROR "A Debug build's C++ runtime does not mix with the prebuilt libraries: use RelWithDebInfo")
endif()

set(FPP_DEPS "" CACHE PATH "The Windows bundle of fpp-dependencies")
if(NOT EXISTS "${FPP_DEPS}/include/drogon")
    message(FATAL_ERROR "FPP_DEPS must name the unpacked Windows bundle of fpp-dependencies (SD/desktop-deps/fetch.ps1)")
endif()

get_filename_component(SRC "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 17)
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT Embedded)
# Not NDEBUG, which CMake would add: the makefiles don't.
set(CMAKE_C_FLAGS_RELWITHDEBINFO "/O2")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "/O2")
set(CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO "/DEBUG /OPT:REF /INCREMENTAL:NO")
# Next to the sources, where the other platforms have theirs.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${SRC}")

# The launcher, before the settings below: it has nothing of FPP's in it.
add_subdirectory("${SRC}/../SD/Windows-App" launcher)

add_compile_options(
    /utf-8 /permissive- /Zc:__cplusplus /Zc:preprocessor /bigobj /W1
    # bool mixed with int, #pragma GCC, and const in C function pointers
    /wd4804 /wd4805 /wd4068 /wd4090
    "/FI${SRC}/win32/include/fpp_posix.h")
add_compile_definitions(
    PLATFORM_WINDOWS NOPCH JSON_DLL
    WIN32_LEAN_AND_MEAN NOMINMAX
    _CRT_DECLARE_NONSTDC_NAMES=0 _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
# fpp_posix.h leaves GDI out of windows.h, for its names (ERROR, for one).
set_source_files_properties("${SRC}/win32/WinVideo.cpp" PROPERTIES COMPILE_DEFINITIONS FPP_WITH_GDI)
include_directories("${SRC}")
include_directories(SYSTEM
    "${SRC}/win32/include"
    "${FPP_DEPS}/include"
    "${FPP_DEPS}/include/GraphicsMagick"
    "${FPP_DEPS}/gstreamer/include/gstreamer-1.0"
    "${FPP_DEPS}/gstreamer/include/glib-2.0"
    "${FPP_DEPS}/gstreamer/lib/glib-2.0/include"
    "${FPP_DEPS}/gstreamer/include/orc-0.4"
    "${FPP_DEPS}/gstreamer/include/taglib"
    "${FPP_DEPS}/gstreamer/include")
link_directories("${FPP_DEPS}/lib" "${FPP_DEPS}/gstreamer/lib")
link_libraries(ws2_32 iphlpapi advapi32 shell32 ole32 uuid dbghelp psapi user32 gdi32 winmm avrt)

# fppversion.sh rewrites its files only when the version changed.
add_custom_target(fppversion
    COMMAND "${FPP_DEPS}/bin/busybox.exe" sh fppversion.sh .
    WORKING_DIRECTORY "${SRC}"
    BYPRODUCTS "${SRC}/fppversion.c" "${SRC}/fppversion_defines.h")
# The limits the web pages take from Sequence.h.
set(FPPDEFINES "${SRC}/../www/fppdefines.php")
add_custom_command(OUTPUT "${FPPDEFINES}"
    COMMAND "${FPP_DEPS}/php/php.exe" -n -d short_open_tag=1 fppdefines.php > "${FPPDEFINES}.new"
    COMMAND "${CMAKE_COMMAND}" -E rename "${FPPDEFINES}.new" "${FPPDEFINES}"
    DEPENDS "${SRC}/fppdefines.php" "${SRC}/Sequence.h"
    WORKING_DIRECTORY "${SRC}" VERBATIM)
add_custom_target(fppdefines ALL DEPENDS "${FPPDEFINES}")

function(fpp_program NAME)
    list(TRANSFORM ARGN PREPEND "${SRC}/")
    add_executable(${NAME} ${ARGN} "${SRC}/win32/fpp.manifest")
    add_dependencies(${NAME} fppversion)
endfunction()

# Everything goes into fppd.exe: libfpp uses symbols of fppd's
# (runMainFPPDLoop and others), which a DLL can't leave for the program to
# supply, and the output plugins use libfpp's data (the INSTANCE objects),
# which across a DLL boundary takes __declspec(dllimport).  Each output
# plugin's createPlugin() gets a name of its own, and WinPlugins.cpp finds it
# by the name its library would have.
set(PLUGIN_SOURCES)
set(BUILTIN_PLUGINS)
function(output_plugin NAME)
    string(REPLACE "-" "_" id "${NAME}")
    list(TRANSFORM ARGN PREPEND "${SRC}/")
    set_property(SOURCE ${ARGN} APPEND PROPERTY COMPILE_DEFINITIONS "createPlugin=createPlugin_${id}")
    set(PLUGIN_SOURCES ${PLUGIN_SOURCES} ${ARGN} PARENT_SCOPE)
    set(BUILTIN_PLUGINS "${BUILTIN_PLUGINS}X(${id})" PARENT_SCOPE)
endfunction()
output_plugin(ControlChannel channeloutput/ControlChannelOutput.cpp)
output_plugin(Debug channeloutput/DebugOutput.cpp)
output_plugin(FBMatrix channeloutput/FBMatrix.cpp)
output_plugin(GenericSerial channeloutput/GenericSerial.cpp)
output_plugin(GenericSPI channeloutput/GenericSPI.cpp)
output_plugin(GenericUDP channeloutput/GenericUDPOutput.cpp)
output_plugin(GPIO channeloutput/GPIO.cpp)
output_plugin(GPIO_595 channeloutput/GPIO595.cpp)
output_plugin(HTTPVirtualDisplay channeloutput/HTTPVirtualDisplay.cpp)
output_plugin(HTTPVirtualDisplay3D channeloutput/HTTPVirtualDisplay3D.cpp)
output_plugin(LOR channeloutput/LOR.cpp)
output_plugin(LOREnhanced channeloutput/LOREnhanced.cpp)
output_plugin(matrix-ColorLight5a75 channeloutput/ColorLight-5a-75.cpp channeloutput/RawEthernet.cpp)
output_plugin(MCP23017 channeloutput/MCP23017.cpp)
output_plugin(ModelPixelStrings channeloutput/ModelPixelStrings.cpp)
output_plugin(MQTTOutput channeloutput/MQTTOutput.cpp)
output_plugin(PCF8574 channeloutput/PCF8574.cpp)
output_plugin(Renard channeloutput/USBRenard.cpp)
output_plugin(SPI-nRF24L01 channeloutput/SPInRF24L01.cpp)
output_plugin(UDMX channeloutput/UDMX.cpp)
output_plugin(UDPOutput channeloutput/UDPOutput.cpp channeloutput/UDPPacer.cpp channeloutput/DDP.cpp channeloutput/E131.cpp channeloutput/ArtNet.cpp channeloutput/KiNet.cpp channeloutput/Twinkly.cpp)
output_plugin(USBDMX channeloutput/USBDMX.cpp)
output_plugin(USBPixelnet channeloutput/USBPixelnet.cpp)
output_plugin(USBRelay channeloutput/USBRelay.cpp)
output_plugin(VirtualDisplay channeloutput/VirtualDisplay.cpp)
set_property(SOURCE "${SRC}/win32/WinPlugins.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "FPP_BUILTIN_PLUGINS=${BUILTIN_PLUGINS}")

fpp_program(fppd
    fppversion.c
    CapeLicenseNotify.cpp
    channeloutput/ChannelOutput.cpp
    channeloutput/ChannelOutputSetup.cpp
    channeloutput/channeloutputthread.cpp
    channeloutput/ColorOrder.cpp
    channeloutput/Matrix.cpp
    channeloutput/PanelInterleaveHandler.cpp
    channeloutput/PanelMatrix.cpp
    channeloutput/PixelString.cpp
    channeloutput/processors/BrightnessOutputProcessor.cpp
    channeloutput/processors/ClampValueOutputProcessor.cpp
    channeloutput/processors/ColorOrderOutputProcessor.cpp
    channeloutput/processors/FoldOutputProcessor.cpp
    channeloutput/processors/HoldValueOutputProcessor.cpp
    channeloutput/processors/OutputProcessor.cpp
    channeloutput/processors/OverrideZeroOutputProcessor.cpp
    channeloutput/processors/RemapOutputProcessor.cpp
    channeloutput/processors/ScaleValueOutputProcessor.cpp
    channeloutput/processors/SetValueOutputProcessor.cpp
    channeloutput/processors/ThreeToFourOutputProcessor.cpp
    channeloutput/SerialChannelOutput.cpp
    channeloutput/serialutil.cpp
    channeloutput/stringtesters/PixelCountStringTester.cpp
    channeloutput/stringtesters/PixelFadeStringTester.cpp
    channeloutput/stringtesters/PixelStringTester.cpp
    channeloutput/stringtesters/PortNumberStringTester.cpp
    channeloutput/ThreadedChannelOutput.cpp
    channeloutput/VirtualDisplayBase.cpp
    channeltester/ChannelTester.cpp
    channeltester/OutputTester.cpp
    channeltester/RGBChase.cpp
    channeltester/RGBCycle.cpp
    channeltester/RGBFill.cpp
    channeltester/SingleChase.cpp
    channeltester/TestPatternBase.cpp
    command.cpp
    commands/Commands.cpp
    commands/Condition.cpp
    commands/EventCommands.cpp
    commands/IfCommand.cpp
    commands/MediaCommands.cpp
    commands/PlaylistCommands.cpp
    commands/VariableCommands.cpp
    common.cpp
    common_mini.cpp
    CurlManager.cpp
    e131bridge.cpp
    effects.cpp
    EPollManager.cpp
    Events.cpp
    FileMonitor.cpp
    fppd.cpp
    fpphttp_compat.cpp
    FPPLocale.cpp
    framebuffer/FrameBuffer.cpp
    framebuffer/IOCTLFrameBuffer.cpp
    framebuffer/KMSFrameBuffer.cpp
    framebuffer/SocketFrameBuffer.cpp
    framebuffer/X11FrameBuffer.cpp
    fseq/FSEQFile.cpp
    gpio.cpp
    httpAPI.cpp
    log.cpp
    MDNSBackendAvahi.cpp
    MDNSBackendBonjour.cpp
    MDNSManager.cpp
    mediadetails.cpp
    mediaoutput/AES67Manager.cpp
    mediaoutput/AudioLevelMonitor.cpp
    mediaoutput/AudioOutputStream.cpp
    mediaoutput/AudioSourceRegistry.cpp
    mediaoutput/DesktopAudioGroups.cpp
    mediaoutput/DesktopAudioMixer.cpp
    mediaoutput/DesktopLiveAudio.cpp
    mediaoutput/DesktopLiveInput.cpp
    mediaoutput/DesktopOpus.cpp
    mediaoutput/DesktopPacedDevice.cpp
    mediaoutput/DesktopResampler.cpp
    mediaoutput/DesktopVban.cpp
    mediaoutput/DesktopOutputStream.cpp
    mediaoutput/DrmCards.cpp
    mediaoutput/GStreamerOut.cpp
    mediaoutput/mediaoutput.cpp
    mediaoutput/MediaOutputBase.cpp
    mediaoutput/OpusRTPManager.cpp
    mediaoutput/PipeWireGraphConfig.cpp
    mediaoutput/PipeWireOutputStream.cpp
    mediaoutput/RTSPOutputManager.cpp
    mediaoutput/StreamSlotManager.cpp
    mediaoutput/V4L2Device.cpp
    mediaoutput/VideoDisplay.cpp
    mediaoutput/VideoInputManager.cpp
    mediaoutput/VideoOutputManager.cpp
    mediaoutput/WasapiDevice.cpp
    mqtt.cpp
    MultiSync.cpp
    NetworkController.cpp
    NetworkMonitor.cpp
    win32/MDNSBackendWindows.cpp
    win32/WinVideo.cpp
    OutputMonitor.cpp
    overlays/PixelOverlay.cpp
    overlays/PixelOverlayEffects.cpp
    overlays/PixelOverlayModel.cpp
    overlays/PixelOverlayModelFB.cpp
    overlays/PixelOverlayModelSub.cpp
    overlays/PolarBufferMap.cpp
    overlays/TextColorizer.cpp
    overlays/wled/colorpalettes.cpp
    overlays/wled/colors.cpp
    overlays/wled/colorutils.cpp
    overlays/wled/crgb.cpp
    overlays/wled/FX.cpp
    overlays/wled/FX_2Dfcn.cpp
    overlays/wled/FX_fcn.cpp
    overlays/wled/FXparticleSystem.cpp
    overlays/wled/hsv2rgb.cpp
    overlays/wled/kiss_fft.c
    overlays/wled/kiss_fftr.c
    overlays/wled/noise.cpp
    overlays/wled/util.cpp
    overlays/wled/wled.cpp
    overlays/wled/wled_math.cpp
    overlays/WLEDEffects.cpp
    ping.cpp
    Player.cpp
    playlist/Playlist.cpp
    playlist/PlaylistEntryBase.cpp
    playlist/PlaylistEntryBoth.cpp
    playlist/PlaylistEntryBranch.cpp
    playlist/PlaylistEntryCommand.cpp
    playlist/PlaylistEntryDynamic.cpp
    playlist/PlaylistEntryImage.cpp
    playlist/PlaylistEntryMedia.cpp
    playlist/PlaylistEntryPause.cpp
    playlist/PlaylistEntryPlaylist.cpp
    playlist/PlaylistEntryRemap.cpp
    playlist/PlaylistEntryScript.cpp
    playlist/PlaylistEntrySequence.cpp
    playlist/PlaylistEntryURL.cpp
    Plugins.cpp
    PluginWebSocket.cpp
    RecurringTasks.cpp
    ScheduleEntry.cpp
    Scheduler.cpp
    scripts.cpp
    sensors/ADS7828.cpp
    sensors/IIOSensorSource.cpp
    sensors/MultiSensorSource.cpp
    sensors/MuxSensorSource.cpp
    sensors/Sensors.cpp
    Sequence.cpp
    settings.cpp
    SpawnProcess.cpp
    StatusWebSocket.cpp
    SunRise.cpp
    Timers.cpp
    util/ExpressionProcessor.cpp
    util/GPIOUtils.cpp
    util/I2CUtils.cpp
    util/RegExCache.cpp
    util/SPIUtils.cpp
    util/tinyexpr.c
    util/TmpFileGPIO.cpp
    Variables.cpp
    Warnings.cpp
    win32/WinAudio.cpp
    win32/WinCrash.cpp
    win32/WinPlugins.cpp
    win32/WinPosix.cpp
    win32/WinSerial.cpp
    WLEDAPIResponder.cpp
    WLEDAudioSync.cpp
)
target_sources(fppd PRIVATE ${PLUGIN_SOURCES})
target_link_libraries(fppd
    dnsapi
    gstreamer-1.0 gstbase-1.0 gstapp-1.0 gstnet-1.0 gstaudio-1.0 gstvideo-1.0 gstpbutils-1.0
    gstrtp-1.0 gstrtsp-1.0 gstrtspserver-1.0 gstsdp-1.0 gobject-2.0 glib-2.0 gio-2.0
    curl z tag ssl crypto drogon trantor jsoncpp mosquitto zstd libusb-1.0
    GraphicsMagick++ GraphicsMagick GraphicsMagickWand)

fpp_program(fpp
    fppversion.c
    common.cpp
    common_mini.cpp
    fpp.cpp
    log.cpp
    settings.cpp
    win32/WinAudio.cpp
    win32/WinPosix.cpp
    win32/WinSerial.cpp
)
target_link_libraries(fpp jsoncpp curl)

# The web pages get a sequence's details from it.
fpp_program(fsequtils
    fppversion.c
    common.cpp
    common_mini.cpp
    fseq/FSEQFile.cpp
    fseq/FSEQUtils.cpp
    log.cpp
    Warnings.cpp
    win32/WinPosix.cpp
    win32/WinSerial.cpp
)
target_link_libraries(fsequtils jsoncpp curl zstd z)

# Sets pixel overlay models from scripts, through fppd's API.
fpp_program(fppmm
    fppversion.c
    common.cpp
    common_mini.cpp
    fppmm.cpp
    log.cpp
    win32/WinPosix.cpp
    win32/WinSerial.cpp
)
target_link_libraries(fppmm jsoncpp curl)

# Started by fppd, to report it if it crashes.  Nothing of fppd's in it.
fpp_program(fpp-crashreport
    win32/WinCrashReport.cpp
    win32/WinPosix.cpp
)
target_link_libraries(fpp-crashreport version)

fpp_program(fpp-frontdoor
    frontdoor/Bcrypt.cpp
    frontdoor/Compress.cpp
    frontdoor/Desktop.cpp
    frontdoor/FrontDoor.cpp
    frontdoor/HostStatus.cpp
    frontdoor/Policy.cpp
    frontdoor/Proxy.cpp
    frontdoor/Relay.cpp
    frontdoor/Supervisor.cpp
    frontdoor/Upstream.cpp
    frontdoor/WsProxy.cpp
    win32/WinPosix.cpp
)
target_link_libraries(fpp-frontdoor drogon trantor jsoncpp z ssl crypto)
