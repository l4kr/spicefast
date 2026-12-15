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

std::vector<Fix> fixes_for(GameKind kind) {
    switch (kind) {
    case GameKind::Vortex:
        return {fix_camera(), fix_serial(), fix_backup(), fix_wave(), fix_online(), fix_warning(),
                fix_eventlog(), fix_loader(), fix_settle(), fix_sound(), fix_propcache(), fix_cstream(), fix_mfcache(), fix_fontprep(), fix_glyph(), fix_avsmem(), fix_waveasync(), fix_outline(), fix_bootscene(), fix_sleeps(), fix_lzprefetch(), fix_fontasync(), fix_adpcm(), fix_bootfiles(), fix_readahead(), fix_asio(), fix_sdvxpace()};
    case GameKind::Iidx:
        return {fix_iidxscene(), fix_bootfiles(), fix_readahead(), fix_monitorcheck(), fix_monitorrate(), fix_iidxlogo(), fix_iidxwaits(), fix_iidxbackup(), fix_iidxcharts(), fix_iidxfonts(), fix_iidxoutline(), fix_iidxpack(), fix_iidxifs(), fix_xrpccache(), fix_serial(), fix_eventlog(), fix_cstream(), fix_fontprep(), fix_glyph(), fix_avsmem(), fix_adpcm(), fix_asio(), fix_iidxpace()};
    case GameKind::Gitadora:
        return {fix_gdwaits(), fix_gdglyph(), fix_gdpack(), fix_gdlzss(), fix_gdafp(), fix_gdaddr(), fix_serial(), fix_eventlog(), fix_cstream(), fix_bootfiles(), fix_readahead(), fix_fontprep(), fix_gdcache(), fix_avsmem(), fix_gdasio(), fix_propcache(), fix_gddrive(), fix_gdboot()};
    default:
        return {};
    }
}
