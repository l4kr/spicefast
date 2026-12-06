@echo off
setlocal
set "PATH=%PATH%;C:\Program Files (x86)\Microsoft Visual Studio\Installer"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist out mkdir out
set F=/nologo /O2 /MT /EHsc /std:c++20 /utf-8 /W3 /DNOMINMAX /Foout/
set G=%SPICEFAST_GAME%
cl %F% tests\test_scan.cpp src\scan.cpp /Fe:out\test_scan.exe || exit /b 1
out\test_scan.exe || exit /b 1
cl %F% tests\test_units.cpp src\eventlog_cache.cpp src\s3p.cpp src\cache_prune.cpp src\launch_args.cpp src\instance_lock.cpp src\boot_timing.cpp src\splash_layout.cpp /Fe:out\test_units.exe /link user32.lib || exit /b 1
out\test_units.exe || exit /b 1
cl %F% tests\test_lzprefetch.cpp src\lzprefetch.cpp src\avslz.cpp /Fe:out\test_lzprefetch.exe || exit /b 1
out\test_lzprefetch.exe || exit /b 1
cl %F% tests\test_avslz.cpp src\avslz.cpp /Fe:out\test_avslz.exe || exit /b 1
if defined G out\test_avslz.exe "%G%" || exit /b 1
cl %F% tests\test_ifs.cpp src\ifs.cpp src\kbin.cpp src\avslz.cpp /Fe:out\test_ifs.exe /link bcrypt.lib || exit /b 1
if defined G out\test_ifs.exe "%G%\data\graphics\game_over\go_konoha.ifs" go_konoha out\konoha.raw || exit /b 1
set M=vendor\minhook\src
set SRC=src\fastboot.cpp src\fixes.cpp src\fix_camera.cpp src\fix_serial.cpp src\fix_backup.cpp src\fix_warning.cpp src\fix_online.cpp src\fix_wave.cpp src\fix_eventlog.cpp src\fix_loader.cpp src\fix_settle.cpp src\fix_sound.cpp src\fix_propcache.cpp src\fix_cstream.cpp src\mfcache.cpp src\fix_glyph.cpp src\fix_avsmem.cpp src\fix_waveasync.cpp src\fix_outline.cpp src\fix_bootscene.cpp src\tsc_cache.cpp src\fix_sleeps.cpp src\fix_lzprefetch.cpp src\lzprefetch.cpp src\fix_fontasync.cpp src\trace.cpp src\splash.cpp src\splash_layout.cpp src\ifs.cpp src\kbin.cpp src\avslz.cpp src\eventlog_cache.cpp src\s3p.cpp src\cache_prune.cpp src\boot_timing.cpp src\launch_args.cpp src\scan.cpp src\spice_side.cpp
set MH=%M%\buffer.c %M%\hook.c %M%\trampoline.c %M%\hde\hde64.c
set L=mfplat.lib mfuuid.lib mf.lib ole32.lib winmm.lib shell32.lib gdi32.lib user32.lib bcrypt.lib
cl %F% /LD /Isrc /Ivendor\minhook\include /Ivendor\sdk %SRC% %MH% /Fe:out\spicefast.dll /link %L% || exit /b 1
cl %F% /Isrc /Ivendor\minhook\include /Ivendor\sdk tests\test_locate.cpp %SRC% %MH% /Fe:out\test_locate.exe /link %L% || exit /b 1
if defined G out\test_locate.exe "%G%\modules" || exit /b 1
cl %F% src\launcher.cpp src\launch_args.cpp src\instance_lock.cpp src\splash_layout.cpp /Fe:out\spicefast.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTUAC:"level='requireAdministrator'" user32.lib shell32.lib || exit /b 1
exit /b 0
