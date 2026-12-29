#include "fixes.h"

Fix fix_gddrive();
Fix fix_camera();
Fix fix_serial();
Fix fix_backup();
Fix fix_warning();
Fix fix_online();
Fix fix_wave();
Fix fix_eventlog();
Fix fix_loader();
Fix fix_settle();
Fix fix_sound();
Fix fix_propcache();
Fix fix_cstream();
Fix fix_mfcache();
Fix fix_glyph();
Fix fix_avsmem();
Fix fix_waveasync();
Fix fix_outline();
Fix fix_bootscene();
Fix fix_sleeps();
Fix fix_lzprefetch();
Fix fix_fontasync();
Fix fix_iidxscene();
Fix fix_monitorcheck();
Fix fix_monitorrate();
Fix fix_iidxlogo();
Fix fix_bootfiles();
Fix fix_iidxwaits();
Fix fix_iidxcharts();
Fix fix_iidxfonts();
Fix fix_fontprep();
Fix fix_iidxbackup();
Fix fix_iidxoutline();
Fix fix_iidxpack();
Fix fix_iidxifs();
Fix fix_adpcm();
Fix fix_gdasio();
Fix fix_gdboot();
Fix fix_gdwaits();
Fix fix_gdglyph();
Fix fix_gdpack();
Fix fix_gdlzss();
Fix fix_gdafp();
Fix fix_gdcache();
Fix fix_gdaddr();
Fix fix_xrpccache();
Fix fix_asio();
Fix fix_readahead();
Fix fix_iidxpace();
Fix fix_sdvxpace();
Fix fix_clockwait();
Fix fix_scores();

static Fix as(const char *key, Fix fix) {
    fix.key = key;
    return fix;
}

std::vector<Fix> fixes_for(GameKind kind) {
    switch (kind) {
    case GameKind::Vortex:
        return {fix_camera(), fix_serial(), fix_backup(), fix_wave(), fix_online(), fix_warning(),
                fix_eventlog(), fix_loader(), fix_settle(), fix_sound(), fix_propcache(), fix_cstream(), fix_mfcache(), fix_fontprep(), fix_glyph(), fix_avsmem(), fix_waveasync(), fix_outline(), fix_bootscene(), fix_sleeps(), fix_lzprefetch(), fix_fontasync(), fix_adpcm(), fix_bootfiles(), fix_readahead(), fix_asio(), fix_sdvxpace(), fix_clockwait(), fix_scores()};
    case GameKind::Iidx:
        return {fix_iidxscene(), as("files", fix_bootfiles()), as("files", fix_readahead()), as("monitor", fix_monitorcheck()), as("monitor", fix_monitorrate()),
                as("logo", fix_iidxlogo()), as("waits", fix_iidxwaits()), as("waits", fix_iidxbackup()), as("charts", fix_iidxcharts()), as("fonts", fix_iidxfonts()),
                as("outline", fix_iidxoutline()), as("outline", fix_iidxpack()), as("lz", fix_iidxifs()), as("clear", fix_xrpccache()), as("serial", fix_serial()),
                as("checks", fix_eventlog()), as("lz", fix_cstream()), as("fonts", fix_fontprep()), as("glyphs", fix_glyph()), as("memcpy", fix_avsmem()),
                as("audio", fix_adpcm()), as("asio", fix_asio()), as("pace", fix_iidxpace()), as("clock", fix_clockwait())};
    case GameKind::Gitadora:
        return {fix_gdwaits(), as("glyphs", fix_gdglyph()), as("glyphs", fix_gdpack()), as("lz", fix_gdlzss()), as("files", fix_gdafp()), as("addr", fix_gdaddr()),
                as("serial", fix_serial()), as("checks", fix_eventlog()), as("lz", fix_cstream()), as("files", fix_bootfiles()), as("files", fix_readahead()),
                as("fonts", fix_fontprep()), as("glyphs", fix_gdcache()), as("memcpy", fix_avsmem()), as("asio", fix_gdasio()), as("xml", fix_propcache()),
                as("checks", fix_gddrive()), as("clock", fix_clockwait()), fix_gdboot()};
    default:
        return {};
    }
}
