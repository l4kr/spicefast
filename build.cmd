@echo off
setlocal
set "PATH=%PATH%;C:\Program Files (x86)\Microsoft Visual Studio\Installer"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist out mkdir out
set F=/nologo /O2 /MT /EHsc /std:c++20 /utf-8 /W3 /DNOMINMAX /Foout/
set G=%SPICEFAST_GAME%
set I=%SPICEFAST_IIDX%
set D=%SPICEFAST_GD%
cl %F% tests\test_scan.cpp src\scan.cpp /Fe:out\test_scan.exe || exit /b 1
out\test_scan.exe || exit /b 1
cl %F% tests\test_units.cpp src\eventlog_cache.cpp src\s3p.cpp src\cache_prune.cpp src\launch_args.cpp src\once_pick.cpp src\instance_lock.cpp src\boot_timing.cpp src\splash_layout.cpp src\splash_paint.cpp src\art_place.cpp src\game_id.cpp src\refresh_judge.cpp src\boot_files.cpp src\chart_cache.cpp src\font_prep.cpp src\outline_pass.cpp src\adpcm.cpp src\atlas_pack.cpp src\ip_table.cpp src\gd_steps.cpp src\gd_pack.cpp src\gd_lzss.cpp src\gd_afp.cpp src\read_ahead.cpp src\rect_copy.cpp src\asio_lookup.cpp src\xrpc_cache.cpp src\kbin.cpp src\avslz.cpp src\hang_report.cpp src\std_relay.cpp src\clock_wait.cpp src\memory_room.cpp src\score_wait.cpp src\scan.cpp /Fe:out\test_units.exe /link advapi32.lib iphlpapi.lib user32.lib shell32.lib gdi32.lib msacm32.lib bcrypt.lib || exit /b 1
out\test_units.exe || exit /b 1
cl %F% tests\test_lzprefetch.cpp src\lzprefetch.cpp src\avslz.cpp src\memory_room.cpp /Fe:out\test_lzprefetch.exe || exit /b 1
out\test_lzprefetch.exe || exit /b 1
cl %F% tests\test_avslz.cpp src\avslz.cpp /Fe:out\test_avslz.exe || exit /b 1
if defined G out\test_avslz.exe "%G%" || exit /b 1
cl %F% tests\test_ifs.cpp src\ifs.cpp src\kbin.cpp src\avslz.cpp /Fe:out\test_ifs.exe /link bcrypt.lib || exit /b 1
if defined G out\test_ifs.exe "%G%\data\graphics\game_over\go_konoha.ifs" go_konoha out\konoha.raw || exit /b 1
set M=vendor\minhook\src
ml64 /nologo /c /Foout\trace_thunk.obj src\trace_thunk.asm || exit /b 1
set SRC=out\trace_thunk.obj src\fastboot.cpp src\fixes.cpp src\fix_camera.cpp src\fix_serial.cpp src\fix_backup.cpp src\fix_warning.cpp src\once_pick.cpp src\fix_online.cpp src\fix_wave.cpp src\fix_eventlog.cpp src\fix_loader.cpp src\fix_settle.cpp src\fix_sound.cpp src\fix_propcache.cpp src\fix_cstream.cpp src\mfcache.cpp src\fix_glyph.cpp src\fix_avsmem.cpp src\fix_waveasync.cpp src\fix_outline.cpp src\fix_bootscene.cpp src\tsc_cache.cpp src\fix_sleeps.cpp src\fix_lzprefetch.cpp src\lzprefetch.cpp src\fix_fontasync.cpp src\trace.cpp src\splash.cpp src\splash_layout.cpp src\ifs.cpp src\kbin.cpp src\avslz.cpp src\eventlog_cache.cpp src\s3p.cpp src\cache_prune.cpp src\boot_timing.cpp src\launch_args.cpp src\scan.cpp src\spice_side.cpp src\game_id.cpp src\fix_iidxscene.cpp src\fix_monitorcheck.cpp src\fix_iidxlogo.cpp src\fix_bootfiles.cpp src\fix_iidxwaits.cpp src\fix_iidxcharts.cpp src\fix_iidxfonts.cpp src\fix_fontprep.cpp src\font_prep.cpp src\fix_iidxoutline.cpp src\outline_pass.cpp src\chart_cache.cpp src\boot_files.cpp src\refresh_judge.cpp src\splash_d3d.cpp src\splash_paint.cpp src\art_place.cpp src\instance_lock.cpp src\adpcm.cpp src\fix_adpcm.cpp src\atlas_pack.cpp src\fix_iidxpack.cpp src\fix_iidxpace.cpp src\fix_sdvxpace.cpp src\fix_gdasio.cpp src\fix_gdcache.cpp src\fix_gdboot.cpp src\fix_gddrive.cpp src\fix_gdwaits.cpp src\fix_gdglyph.cpp src\fix_gdpack.cpp src\fix_gdafp.cpp src\gd_pack.cpp src\gd_lzss.cpp src\gd_afp.cpp src\rect_copy.cpp src\fix_gdlzss.cpp src\gd_steps.cpp src\fix_readahead.cpp src\read_ahead.cpp src\fix_gdaddr.cpp src\fix_asio.cpp src\asio_lookup.cpp src\ip_table.cpp src\xrpc_cache.cpp src\fix_xrpccache.cpp src\hang_report.cpp src\std_relay.cpp src\clock_wait.cpp src\fix_clockwait.cpp src\memory_room.cpp src\score_wait.cpp src\fix_scores.cpp
set MH=%M%\buffer.c %M%\hook.c %M%\trampoline.c %M%\hde\hde64.c
set L=mfplat.lib mfuuid.lib mf.lib ole32.lib winmm.lib shell32.lib gdi32.lib user32.lib bcrypt.lib dxgi.lib msacm32.lib iphlpapi.lib
cl %F% tests\test_trace.cpp out\trace_thunk.obj /Fe:out\test_trace.exe || exit /b 1
out\test_trace.exe || exit /b 1
cl %F% /LD /Isrc /Ivendor\minhook\include /Ivendor\sdk %SRC% %MH% /Fe:out\spicefast.dll /link %L% || exit /b 1
cl %F% /Isrc /Ivendor\minhook\include /Ivendor\sdk tests\test_locate.cpp %SRC% %MH% /Fe:out\test_locate.exe /link %L% || exit /b 1
if defined G out\test_locate.exe "%G%\modules" || exit /b 1
if defined I out\test_locate.exe "%I%\modules" || exit /b 1
if defined D out\test_locate.exe "%D%\modules" || exit /b 1
if defined D out\test_locate.exe "%D%\modules" hz120 || exit /b 1
cl %F% /Isrc /Ivendor\minhook\include /Ivendor\sdk tests\test_actlog.cpp %SRC% %MH% /Fe:out\test_actlog.exe /link %L% || exit /b 1
if defined D out\test_actlog.exe "%D%\modules" || exit /b 1
cl %F% /LD tests\stub_game.cpp /Fe:out\soundvoltex.dll || exit /b 1
cl %F% /Isrc /Ivendor\minhook\include /Ivendor\sdk tests\test_d3d_splash.cpp src\splash_d3d.cpp src\splash_paint.cpp src\art_place.cpp src\splash_layout.cpp %MH% /Fe:out\test_d3d_splash.exe /link d3d9.lib user32.lib gdi32.lib || exit /b 1
out\test_d3d_splash.exe || exit /b 1
cl %F% /Isrc /Ivendor\minhook\include /Ivendor\sdk tests\test_d3d_fullscreen.cpp src\splash_d3d.cpp src\splash_paint.cpp src\art_place.cpp src\splash_layout.cpp %MH% /Fe:out\test_d3d_fullscreen.exe /link d3d9.lib user32.lib gdi32.lib || exit /b 1
if defined SPICEFAST_FULLSCREEN out\test_d3d_fullscreen.exe out\soundvoltex.dll || exit /b 1
cl %F% /LD tests\stub_game.cpp /Fe:out\gdxg.dll || exit /b 1
cl %F% /Isrc /Ivendor\minhook\include /Ivendor\sdk tests\test_d3d_gitadora.cpp src\splash_d3d.cpp src\splash_paint.cpp src\art_place.cpp src\splash_layout.cpp %MH% /Fe:out\test_d3d_gitadora.exe /link d3d9.lib user32.lib gdi32.lib || exit /b 1
out\test_d3d_gitadora.exe || exit /b 1
cl %F% /Isrc /Ivendor\minhook\include /Ivendor\sdk tests\test_d3d_warm.cpp src\splash_d3d.cpp src\splash_paint.cpp src\art_place.cpp src\splash_layout.cpp %MH% /Fe:out\test_d3d_warm.exe /link d3d9.lib user32.lib gdi32.lib || exit /b 1
out\test_d3d_warm.exe || exit /b 1
out\test_d3d_warm.exe closed || exit /b 1
out\test_d3d_warm.exe hooks || exit /b 1
out\test_d3d_warm.exe late || exit /b 1
exit /b 0
