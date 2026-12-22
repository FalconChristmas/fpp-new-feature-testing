# FPP.exe, what the Start menu runs.  Part of src/win32/CMakeLists.txt.
# Built as fpp-launcher.exe: next to fpp.exe, Windows would take it for that.
# The C runtime is in it, so it can say what is wrong when the rest won't start.
add_executable(fpp-launcher WIN32 Launcher.cpp Launcher.rc Launcher.manifest)
set_property(TARGET fpp-launcher PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
target_compile_options(fpp-launcher PRIVATE /utf-8 /permissive- /W3)
target_compile_definitions(fpp-launcher PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(fpp-launcher user32 gdi32 shell32 ole32 advapi32 comctl32 ws2_32)
